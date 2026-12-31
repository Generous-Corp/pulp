# macOS platform harness and key-equivalent tests.
# Included by test/CMakeLists.txt; keep related test registrations here.
# ── Mac platform-test harness ────────────────────────────────
#
# Catch2 fixture that brings up a hidden NSWindow + CAMetalLayer host
# WITHOUT calling makeKeyAndOrderFront / activateIgnoringOtherApps, so
# tests can exercise window_host_mac.mm code paths (set_design_viewport,
# paint_scene, mouse-coordinate inverse mapping, resize → contentsScale)
# that today are structurally untestable from plain Catch2.
#
# Covers the hidden window / capture_back_buffer_png contract plus
# synthetic mouse, wheel, and context-menu consumers.
# The target is macOS+Skia-only because it drives real NSWindow and
# CAMetalLayer objects rather than a mock platform backend.
pulp_test_retired_in_vellum_mode(pulp-test-mac-platform-harness _pulp_retired)
if(APPLE AND NOT PULP_IOS AND PULP_HAS_SKIA AND NOT _pulp_retired)
    add_executable(pulp-test-mac-platform-harness
        test_mac_platform_harness.cpp
        mac_window_harness.mm
    )
    target_link_libraries(pulp-test-mac-platform-harness PRIVATE
        pulp::view
        pulp::view-script
        Catch2::Catch2WithMain
        "-framework AppKit"
        "-framework Metal"
        "-framework QuartzCore"
    )
    target_include_directories(pulp-test-mac-platform-harness PRIVATE
        ${CMAKE_SOURCE_DIR}/external/miniz)
    # The ELYSIUM cases read design fixtures from the planning submodule and
    # skip when it is not checked out.
    pulp_test_data(pulp-test-mac-platform-harness PATHS planning)
    catch_discover_tests(pulp-test-mac-platform-harness)
endif()

# Grouped executable (pulp_add_test_group in tools/cmake/PulpTestSuite.cmake):
# the AppKit suites that link only pulp::view share one binary; each keeps its
# own registration and properties. The group links the union of their
# frameworks and pulls the PulpView / PulpPluginView archive members with -u,
# because several cases message those classes without referencing a C++
# symbol from window_host_mac.mm. A suite stays on its own when it needs its
# own process or compile line: the Skia-only platform harness (pulp::view-script
# plus the miniz include root), foreign-framework coexistence (pulp::events;
# it measures a process shared with one foreign window), the CoreMIDI
# client (pulp::midi; one client per process is the invariant), and the live
# hover-cursor suite, which drives the real system pointer.
if(APPLE AND NOT PULP_IOS)
    pulp_add_test_group(pulp-test-group-mac-view LIBRARIES pulp::view)
    pulp_test_retired_in_vellum_mode(pulp-test-group-mac-view _pulp_retired)
    if(NOT _pulp_retired)
        target_link_libraries(pulp-test-group-mac-view PRIVATE
            "-framework AppKit"
            "-framework CoreVideo"
            "-framework QuartzCore")
        target_link_options(pulp-test-group-mac-view PRIVATE
            "LINKER:-u,_OBJC_CLASS_$_PulpView"
            "LINKER:-u,_OBJC_CLASS_$_PulpPluginView")
    endif()
endif()
if(APPLE AND NOT PULP_IOS)
    # Frame-timing seam of the CVDisplayLink-driven macOS hosts: the nominal
    # (first-frame / wake) interval seed, whether the CPU plugin-view host runs a
    # render link for a NATIVE (non-scripted) editor, what that link costs while
    # the editor is static (it runs inside a DAW), and that PulpView's teardown
    # drops its pointers into the freed host. All four answers come from
    # CoreVideo/AppKit, so they cannot be pinned from a portable C++ test.
    pulp_add_test_suite(pulp-test-mac-frame-timing GROUP pulp-test-group-mac-view
        SOURCES test_mac_frame_timing.mm
        LIBRARIES pulp::view)
    # CVDisplayLink is deprecated in macOS 15 but is still the only vsync source
    # the hosts use (see window_host_mac.mm); the header under test calls it.
    set_source_files_properties(test_mac_frame_timing.mm PROPERTIES
        COMPILE_OPTIONS -Wno-deprecated-declarations)
endif()
if(APPLE AND NOT PULP_IOS)
    # Pin the invariant -[PulpView liveFocusedView] depends on:
    # ~View() must auto-clear focused_input_ so the
    # accessor can safely re-sync the ivar to nullptr before any deref.
    pulp_add_test_suite(pulp-test-mac-mousedown-stale-focus GROUP pulp-test-group-mac-view
        SOURCES test_mac_mousedown_stale_focus.mm
        LIBRARIES pulp::view)
endif()
if(APPLE AND NOT PULP_IOS)
    # The runtime half of opening a document: the NSApplication delegate that
    # receives application:openURLs:. It drives the real installed delegate,
    # because nothing in a unit test can produce the Apple Event the OS sends.
    # The declaration half (CFBundleDocumentTypes) is covered by
    # test_standalone_document_types.cmake; neither half works alone.
    pulp_add_test_suite(pulp-test-mac-open-document GROUP pulp-test-group-mac-view
        SOURCES test_mac_open_document.mm
        LIBRARIES pulp::view)
endif()
if(APPLE AND NOT PULP_IOS)
    # Pin macOS performKeyEquivalent routing, text-input
    # protocol conformance, and TextEditor-specific command priority.
    pulp_add_test_suite(pulp-test-mac-perform-key-equivalent GROUP pulp-test-group-mac-view
        SOURCES test_mac_perform_key_equivalent.mm
        LIBRARIES pulp::view)
endif()
if(APPLE AND NOT PULP_IOS)
    # Foreign-framework coexistence (PAM WS-6 / G8): a raw non-Pulp NSWindow
    # stands in for any other framework's editor window sharing the process.
    # Pins that the CPU
    # window host's idle pump keeps firing under a modal / event-tracking
    # run-loop mode (the NSRunLoopCommonModes fix in window_host_mac.mm) and
    # that Pulp's own-thread timer, audio-render thread, and UI hit-testing
    # stay correct across the foreign window's open/resize/focus/close.
    add_executable(pulp-test-foreign-framework-coexistence
        test_foreign_framework_coexistence.mm
    )
    target_link_libraries(pulp-test-foreign-framework-coexistence PRIVATE
        pulp::view
        pulp::events
        Catch2::Catch2WithMain
        "-framework AppKit"
    )
    catch_discover_tests(pulp-test-foreign-framework-coexistence)

    # One CoreMIDI client per process, not one per open port. Drives the real
    # CoreMIDI framework because that registration is what the invariant is
    # about; needs no MIDI hardware and opens no ports.
    add_executable(pulp-test-coremidi-shared-client
        test_coremidi_shared_client.cpp
    )
    target_link_libraries(pulp-test-coremidi-shared-client PRIVATE
        pulp::midi
        Catch2::Catch2WithMain
        "-framework CoreMIDI"
    )
    catch_discover_tests(pulp-test-coremidi-shared-client
        PROPERTIES RESOURCE_LOCK pulp_coremidi)

    # A port connected to an endpoint that was replaced (host sleep, unplug)
    # must report closed so its owner reopens it. In-process virtual endpoints
    # against the real framework; skips where no MIDI server is reachable.
    add_executable(pulp-test-coremidi-reconnect
        test_coremidi_reconnect.cpp
    )
    target_link_libraries(pulp-test-coremidi-reconnect PRIVATE
        pulp::midi
        Catch2::Catch2WithMain
        "-framework CoreMIDI"
        "-framework CoreFoundation"
    )
    catch_discover_tests(pulp-test-coremidi-reconnect
        PROPERTIES RESOURCE_LOCK pulp_coremidi)
endif()
if(APPLE AND NOT PULP_IOS)
    # AppKit re-asks which cursor to show when the pointer MOVES and never
    # because the content under a still pointer changed. These cases drive the
    # hosts' frame-path refresh directly, with no synthesized mouse move or
    # click, and assert the cursor AppKit is told to display follows the region
    # that slid under the pointer. Nothing portable can pin it: the answer lives
    # in +[NSCursor currentCursor].
    pulp_add_test_suite(pulp-test-mac-hover-cursor-stationary GROUP pulp-test-group-mac-view
        SOURCES test_mac_hover_cursor_stationary.mm
        LIBRARIES pulp::view)
endif()
if(APPLE AND NOT PULP_IOS)
    # PULP_TEST_POINTER_DRAG spelling contract. The drive it feeds needs a real
    # NSWindow, hit-test, and display link, so the parse is the only part a
    # portable test can pin — and it is where a typo turns an unattended
    # measurement into a silently idle window. Links pulp::view because the
    # parser is defined in window_host_mac_geometry.mm.
    pulp_add_test_suite(pulp-test-mac-test-pointer-drag GROUP pulp-test-group-mac-view
        SOURCES test_mac_test_pointer_drag.cpp
        LIBRARIES pulp::view)
endif()

if(APPLE AND NOT PULP_IOS)
    # Whether a person SEES the cursor change while hovering. The stationary
    # cases above drive the frame-path refresh on a windowless view and assert
    # what the resolver computed; AppKit runs its own cursor pass and can reset
    # that answer before it reaches the screen, so those cases pass whether or
    # not hover works on a real window. These put the shipping view class in a
    # live NSWindow, move the pointer with real CGEvents and no button held,
    # pump the run loop, and read the cursor AppKit settled on.
    #
    # Requires a window-server session, Accessibility trust for synthetic
    # pointer events, and an IDLE machine -- it drives the real pointer, so a
    # human using the mouse corrupts the reading. Each case skips loudly when
    # the session cannot support it rather than reporting a pass it did not
    # measure. Labelled "validation" so it stays off the required headless gate,
    # and "human-input" to mark that it takes over the pointer.
    add_executable(pulp-test-mac-hover-cursor-live
        test_mac_hover_cursor_live.mm
    )
    target_link_libraries(pulp-test-mac-hover-cursor-live PRIVATE
        pulp::view
        Catch2::Catch2WithMain
        "-framework AppKit"
        "-framework ApplicationServices"
    )
    # Pull the host archive member; the cases message the class but reference
    # no C++ symbol from the .mm.
    target_link_options(pulp-test-mac-hover-cursor-live PRIVATE
        "LINKER:-u,_OBJC_CLASS_$_PulpView"
    )
    catch_discover_tests(pulp-test-mac-hover-cursor-live
        # RUN_SERIAL must precede LABELS: LABELS is a list property and would
        # otherwise swallow "RUN_SERIAL;TRUE" as two more labels, letting these
        # cases run concurrently and fight over the one system pointer.
        PROPERTIES RUN_SERIAL TRUE
                   LABELS "validation;mac;cursor;human-input")
endif()
if(APPLE AND NOT PULP_IOS)
    # The cursor a window host applies on a BUTTONLESS hover, when the region
    # under the pointer decides its cursor in a pointer-move handler — the
    # shape a scripted UI has. A region with a statically assigned cursor is
    # resolvable by hit-test alone and cannot see this defect, so the scene
    # carries one only as the positive control. Nothing portable can pin the
    # result: the answer lives in +[NSCursor currentCursor].
    pulp_add_test_suite(pulp-test-mac-hover-cursor-delivery GROUP pulp-test-group-mac-view
        SOURCES test_mac_hover_cursor_delivery.mm
        LIBRARIES pulp::view)
endif()

if(APPLE AND NOT PULP_IOS)
    # A native child NSView attached via attach_native_child_view (a WKWebView,
    # a hosted editor) is not in the Pulp View tree and owns its own cursor,
    # but a macOS tracking area is not occluded by subviews — so the host still
    # gets -mouseMoved: over it. These cases pin that a button-less move there
    # leaves the child's cursor alone, with a control move over Pulp-owned
    # content that must still publish the tree's cursor.
    pulp_add_test_suite(pulp-test-mac-native-child-cursor GROUP pulp-test-group-mac-view
        SOURCES test_mac_native_child_cursor.mm
        LIBRARIES pulp::view)
endif()

if(APPLE AND NOT PULP_IOS)
    # AppKit sends no -mouseMoved: while a right or middle button is held, so a
    # host that re-resolves the cursor only there freezes it for the whole
    # press. These pin that the held-button drag and release re-resolve the
    # cursor under the pointer, and dispatch nothing else, in every host class.
    pulp_add_test_suite(pulp-test-mac-held-button-cursor GROUP pulp-test-group-mac-view
        SOURCES test_mac_held_button_cursor.mm
        LIBRARIES pulp::view)
endif()
if(APPLE AND NOT PULP_IOS)
    # MainThreadScope / MainThreadTimer: posting, owner-gone drops, and firing
    # inside the menu-tracking and modal-panel run-loop modes. Its own process,
    # because the cases measure the main run loop's wake-ups.
    pulp_add_test_suite(pulp-test-platform-main-thread
        SOURCES test_platform_main_thread.mm
        LIBRARIES pulp::platform)
    target_link_libraries(pulp-test-platform-main-thread PRIVATE
        "-framework AppKit"
        "-framework CoreFoundation")
endif()
if(APPLE AND NOT PULP_IOS)
    # Asynchronous alerts, file panels and open_url, including real NSAlert and
    # NSOpenPanel sheets on an offscreen window. Own process: the cases pump
    # the main run loop and hold sheets on a window. Shares the menu suite's
    # lock: a panel opening in a concurrent process can end a tracked menu.
    pulp_add_test_suite(pulp-test-platform-async-dialogs
        SOURCES test_platform_async_dialogs.mm
        LIBRARIES pulp::platform
        PROPERTIES RESOURCE_LOCK pulp_native_menu_tracking)
    target_link_libraries(pulp-test-platform-async-dialogs PRIVATE "-framework Cocoa")
endif()
if(APPLE AND NOT PULP_IOS)
    # Popup windows the client draws into: placement, lifetime, dismissal
    # reasons and the consumed outside click. Own process: the cases dispatch
    # synthetic events through the application. Shares the menu suite's lock:
    # windows ordered in and events dispatched by a concurrent process can end
    # a tracked menu.
    pulp_add_test_suite(pulp-test-platform-popup-window
        SOURCES test_platform_popup_window.mm
        LIBRARIES pulp::platform
        PROPERTIES RESOURCE_LOCK pulp_native_menu_tracking)
    target_link_libraries(pulp-test-platform-popup-window PRIVATE "-framework Cocoa")
endif()
if(APPLE)
    # Per-binary unique Objective-C class names. The fixture dylib links its own
    # copy of pulp-platform, standing in for a second plug-in in the process.
    add_library(pulp-test-objc-unique-fixture MODULE
        fixtures/objc_unique_class/objc_unique_fixture.mm)
    target_link_libraries(pulp-test-objc-unique-fixture PRIVATE
        pulp::platform "-framework Foundation")
    pulp_add_test_suite(pulp-test-platform-objc-unique-class
        SOURCES test_platform_objc_unique_class.mm
        LIBRARIES pulp::platform)
    target_link_libraries(pulp-test-platform-objc-unique-class PRIVATE "-framework Foundation")
    add_dependencies(pulp-test-platform-objc-unique-class pulp-test-objc-unique-fixture)
    target_compile_definitions(pulp-test-platform-objc-unique-class PRIVATE
        PULP_OBJC_UNIQUE_FIXTURE_PATH="$<TARGET_FILE:pulp-test-objc-unique-fixture>")
    pulp_test_spawns(pulp-test-platform-objc-unique-class pulp-test-objc-unique-fixture)
endif()
if(APPLE AND NOT PULP_IOS)
    # Outbound file drags: validation, the recorder seam automation uses, the
    # operation mapping, the drag image, event anchoring and the drag source.
    pulp_add_test_suite(pulp-test-platform-file-drag
        SOURCES test_platform_file_drag.mm
        LIBRARIES pulp::platform)
    target_link_libraries(pulp-test-platform-file-drag PRIVATE "-framework Cocoa")
endif()
if(APPLE AND NOT PULP_IOS)
    # Anchored menus: the NSMenu built from a model, selection reporting for the
    # synchronous and asynchronous APIs, and tracking a real menu on an
    # offscreen window. Own process: the cases run menu tracking loops.
    # One lock with the dialog suite: macOS runs one menu-tracking session at
    # a time, so a menu (or modal panel) opened by a concurrent test process
    # ends this process's tracking before its scripted choice lands.
    pulp_add_test_suite(pulp-test-platform-async-menu
        SOURCES test_platform_async_menu.mm
        LIBRARIES pulp::platform
        PROPERTIES RESOURCE_LOCK pulp_native_menu_tracking)
    target_link_libraries(pulp-test-platform-async-menu PRIVATE "-framework Cocoa")
endif()
if(APPLE AND TARGET pulp-native)
    # integrations/pulp-native: the Metal surface on the real system device in
    # offscreen windows (device, client-presented drawables, sizing, geometry
    # snapshots, two-phase and bounded teardown, several surfaces, visibility).
    add_executable(pulp-test-native-metal-surface test_native_metal_surface.mm)
    target_compile_options(pulp-test-native-metal-surface PRIVATE -fobjc-arc)
    target_link_libraries(pulp-test-native-metal-surface PRIVATE
        pulp::native Catch2::Catch2WithMain
        "-framework AppKit" "-framework Metal" "-framework QuartzCore")
    catch_discover_tests(pulp-test-native-metal-surface)
endif()
if(APPLE AND TARGET pulp-native)
    # integrations/pulp-native: FramePump on the real display link (no link
    # until started, rate cap, one-shot, off-screen pause, delivery thread,
    # no queued frames, start/stop churn).
    add_executable(pulp-test-native-frame-pump test_native_frame_pump.mm)
    target_compile_options(pulp-test-native-frame-pump PRIVATE -fobjc-arc)
    target_link_libraries(pulp-test-native-frame-pump PRIVATE
        pulp::native Catch2::Catch2WithMain "-framework Foundation")
    catch_discover_tests(pulp-test-native-frame-pump)

    # integrations/pulp-native: AppKit event translation (pointer, wheel, key,
    # modifier-only keys, cursors) and the key-routing rule, from synthetic
    # NSEvents and CGEvents.
    add_executable(pulp-test-native-input test_native_input.mm)
    target_compile_options(pulp-test-native-input PRIVATE -fobjc-arc)
    target_link_libraries(pulp-test-native-input PRIVATE
        pulp::native Catch2::Catch2WithMain "-framework AppKit")
    catch_discover_tests(pulp-test-native-input)
endif()
if(APPLE AND TARGET pulp-native)
    # integrations/pulp-native: GlSurface on its offscreen backend (CGL):
    # request fall-through, client-thread context binding, draw and read back,
    # independent surfaces, and two-phase teardown.
    add_executable(pulp-test-native-gl-surface-offscreen test_native_gl_surface_offscreen.cpp)
    target_link_libraries(pulp-test-native-gl-surface-offscreen PRIVATE
        pulp::native Catch2::Catch2WithMain "-framework OpenGL")
    catch_discover_tests(pulp-test-native-gl-surface-offscreen)
endif()
if(APPLE AND TARGET pulp-native)
    # integrations/pulp-native: input reaching the surface's view (pointer,
    # wheel, host-first keys, text and marked text, focus, cursors, drops).
    add_executable(pulp-test-native-surface-input test_native_surface_input.mm)
    target_compile_options(pulp-test-native-surface-input PRIVATE -fobjc-arc)
    target_link_libraries(pulp-test-native-surface-input PRIVATE
        pulp::native Catch2::Catch2WithMain "-framework AppKit" "-framework Metal")
    catch_discover_tests(pulp-test-native-surface-input)
endif()
pulp_test_retired_in_vellum_mode(cmake-native-sdk-consumer _pulp_retired)
if(TARGET pulp-native AND NOT _pulp_retired)
    # The installed SDK carries the native surface: an outside project finds
    # Pulp with COMPONENTS native and links MetalSurface, FramePump and input
    # on macOS, and the input and GL surface parts elsewhere.
    add_test(NAME cmake-native-sdk-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
            "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_native_sdk_consumer.cmake)
    set_tests_properties(cmake-native-sdk-consumer PROPERTIES
        LABELS "cmake;sdk;native-surface"
        RESOURCE_LOCK pulp_sdk_install
        COST 60
        TIMEOUT 600)
endif()

# TextureUploadRecorder (test-only tooling): Metal uploads recorded byte for
# byte, a one-byte control, and the repository-path refusal. Headless: Metal
# needs a device, not a window.
if(APPLE AND NOT PULP_IOS AND TARGET pulp::texture-upload-recorder)
    pulp_add_test_suite(pulp-test-texture-upload-recorder
        SOURCES test_texture_upload_recorder_mac.mm
        LIBRARIES pulp::texture-upload-recorder)
    # The recorder's internal header, for its hook seam.
    target_include_directories(pulp-test-texture-upload-recorder PRIVATE
        "${CMAKE_SOURCE_DIR}/tools/testing/texture_upload_recorder/src")
    set_source_files_properties(test_texture_upload_recorder_mac.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(pulp-test-texture-upload-recorder PRIVATE "-framework Metal" "-framework Foundation")
endif()
