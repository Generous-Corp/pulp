# CMake, install-layout, SDK, signing, and configure smoke tests.
# Included by test/CMakeLists.txt; keep related test registrations here.

# Shared iOS HostApp source contract. This runs without an SDK and catches
# regressions that would otherwise require launching a Simulator app.
add_test(NAME cmake-ios-hostapp-contract
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_hostapp_contract.sh
            ${CMAKE_SOURCE_DIR})
set_tests_properties(cmake-ios-hostapp-contract PROPERTIES
    LABELS "cmake;ios" TIMEOUT 60)

# ctest hides test windows under both Pulp's and Vellum's names for the setting.
add_test(NAME cmake-test-offscreen-environment
    COMMAND ${CMAKE_COMMAND}
        "-DINCLUDE_FILE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpTestOffscreen.cmake"
        -P "${CMAKE_CURRENT_LIST_DIR}/check_test_offscreen_environment.cmake")
set_tests_properties(cmake-test-offscreen-environment PROPERTIES
    LABELS "cmake" TIMEOUT 30)

# iOS AUv3 helper configure smoke (macOS host only; skipped when iOS SDK absent).
# A fresh checkout pays the FetchContent bootstrap cost (~5–7 min on CI macs).
# Local self-hosted runners can exceed that during cache churn, so leave
# enough headroom for the Xcode configure to finish instead of racing CTest.
if(APPLE AND NOT PULP_IOS)
    # Fast compile-only coverage for the iOS-exclusive translation units. The
    # full AUv3 configure/build smokes below stay `slow`; this gate runs in the
    # ordinary PR lane and catches iOS-only source breakage without linking.
    add_test(NAME cmake-ios-source-syntax
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_source_syntax.sh
                "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}" "${choc_SOURCE_DIR}")
    set_tests_properties(cmake-ios-source-syntax PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "cmake;ios;compile"
        TIMEOUT 180)

    # Leg orchestration of the iOS compile gate (Ninja SDK legs, background
    # GPU leg, failure propagation), run against stub toolchain executables.
    if(Python3_Interpreter_FOUND)
        add_test(NAME ios-compile-gate-legs
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_ios_compile_gate_legs.py")
        set_tests_properties(ios-compile-gate-legs PROPERTIES
            LABELS "cmake;ios"
            TIMEOUT 180)

        # What the simulator proof of the iOS AUv3 Vellum editor accepts and
        # refuses. The proof itself runs in ios-auv3-vellum-simulator.yml.
        add_test(NAME ios-auv3-vellum-proof-judge
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_ios_auv3_vellum_judge.py")
        # The host app template typechecks for macOS and iOS.
        add_test(NAME ios-auv3-host-template-typecheck
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_ios_auv3_vellum_lifecycle.py")
        set_tests_properties(ios-auv3-vellum-proof-judge ios-auv3-host-template-typecheck PROPERTIES
            LABELS "cmake;ios;auv3"
            TIMEOUT 120)

        # The ad-hoc signing check the iOS gate runs on the bundles it builds
        # unsigned, against clang-built shallow and deep bundles: the layouts
        # codesign rejects (a top-level Resources/ in a shallow bundle, data in
        # Contents/MacOS) must fail it, the sealed ones must pass.
        add_test(NAME apple-bundle-signing-check
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_apple_bundle_signing.py")
        set_tests_properties(apple-bundle-signing-check PROPERTIES
            SKIP_RETURN_CODE 77
            LABELS "cmake;ios;signing"
            TIMEOUT 180)

        # Shadow-mode identity of an iOS gate run: the digest over the gate's
        # input set + toolchain, the artifact lookup, and the annotation that
        # build.yml's Build step emits. No gating depends on it.
        add_test(NAME ios-gate-digest-selftest
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/ci/test_ios_gate_digest.py")
        set_tests_properties(ios-gate-digest-selftest PROPERTIES
            LABELS "cmake;ios"
            TIMEOUT 120)
    endif()

    add_test(NAME cmake-ios-auv3-configure
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_auv3_configure.sh
                ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-ios-auv3-configure PROPERTIES
        SKIP_RETURN_CODE 77
        # 2700s (45 min) outer budget — configure-only on a warm cache
        # finishes in ~1 min, but the default-on .appex + HostApp build
        # (PULP_IOS_AUV3_SMOKE_BUILD=1, the post-2026-05-27 default)
        # takes 9–10 minutes on cold caches, on top of a 530s configure
        # pass that runs mbedtls / Highway / Yoga FetchContent unpacks
        # before Xcode finishes generating. The shell script's internal
        # timeouts are tighter (600s configure + 1500s build).
        TIMEOUT 2700
        # A from-scratch Xcode build (no ccache there): without this ctest
        # runs other tests on its cores and it misses its own build limit.
        PROCESSORS 4
        # Tagged `slow` for fast-CI exclusion: a fresh-cache
        # configure spends ~3 minutes downloading + unpacking iOS-leg
        # FetchContent sources before the actual smoke fires. Full-CI
        # (push to main / nightly / workflow_dispatch) still runs it.
        LABELS slow)

    # iOS HostApp link-time regression test. Companion to the AUv3
    # configure smoke above; this one always builds the HostApp .app
    # and asserts the produced bundle has a real Info.plist + Mach-O
    # executable + embedded .appex. Catches "pulp-view-core does not
    # link on iOS" regressions like the 2026-05-26 walkthrough that
    # exposed missing pulp::audio and unguarded pulp::host includes.
    add_test(NAME cmake-ios-hostapp-links
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_hostapp_links.sh
                ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-ios-hostapp-links PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 2700
        LABELS slow)
    # iOS HostApp/AUv3 bundle-id containment guard (configure-only, fast):
    # rejects sibling or host-equal extension ids that only fail later at
    # `simctl install`. See cmake/test_ios_hostapp_bundle_guard.sh.
    add_test(NAME cmake-ios-hostapp-bundle-guard
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_hostapp_bundle_guard.sh
                ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-ios-hostapp-bundle-guard PROPERTIES
        LABELS "cmake;ios;auv3" TIMEOUT 60)
endif()
# CLAP bundle Info.plist guard (template-only, fast): CMake's default bundle
# plist leaves CFBundleIdentifier empty and stamps APPL, which costs a real
# bundle id at Developer ID signing and notarisation time.
# See cmake/test_clap_bundle_plist.sh.
add_test(NAME cmake-clap-bundle-plist
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_clap_bundle_plist.sh
            ${CMAKE_SOURCE_DIR})
set_tests_properties(cmake-clap-bundle-plist PROPERTIES
    LABELS "cmake;clap;ship" TIMEOUT 60)
# AU v2 component-type selection smoke — hardens the aufx→aumf flip
# for descriptor.accepts_midi=true. Runs under `cmake -P` so it works
# on every platform without building the Pulp tree.
add_test(NAME cmake-au-v2-type-selection
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_au_v2_type_selection.cmake)
set_tests_properties(cmake-au-v2-type-selection PROPERTIES
    LABELS "cmake;au;au-v2;midi"
    TIMEOUT 30)

# SDL3 Linux X11 extension defaults: which SDL_X11_* options are defaulted OFF
# because their development header is absent.
add_test(NAME cmake-sdl3-linux-x11-defaults
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_sdl3_linux_x11_defaults.cmake)
set_tests_properties(cmake-sdl3-linux-x11-defaults PROPERTIES
    LABELS "cmake;sdl3;linux"
    TIMEOUT 30)

# Standalone document-type / exported-UTType declaration contract. Argument
# validation runs under `cmake -P` everywhere; on macOS the same test also
# configures a throwaway bundle project and reads the Info.plist CMake
# generated, which is the only way to prove the ${MACOSX_BUNDLE_*} keys an
# app gets today survive the switch to a custom plist template.
add_test(NAME cmake-standalone-document-types
    COMMAND ${CMAKE_COMMAND}
        -DPULP_DOC_TYPE_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/standalone-document-types
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_standalone_document_types.cmake)

# The generated panel registrar reads a provider from an exported target
# property, so an installed SDK consumer gets the same panels as an in-tree build.
add_test(NAME cmake-standalone-panel-registrar
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/standalone-panel-registrar
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_standalone_panel_registrar.cmake)
set_tests_properties(cmake-standalone-panel-registrar PROPERTIES TIMEOUT 120)

# The Vellum SDK adapter-probe guard against staged SDK trees: a 0.2.5 SDK
# without bin/vellum-gpu-adapter-probe must fail configure.
add_test(NAME cmake-vellum-adapter-probe-guard
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-adapter-probe-guard
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_adapter_probe_guard.cmake)
set_tests_properties(cmake-vellum-adapter-probe-guard PROPERTIES TIMEOUT 60)

add_test(NAME cmake-plugin-bundle-icon
    COMMAND ${CMAKE_COMMAND}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_bundle_icon.cmake)

# UI_SCRIPT embedding contract: configures, builds and runs a throwaway project
# through the helper every format target uses, and scans the binary for the
# script bytes (present) and the script's absolute source path (absent without
# PULP_DEV_BUILD, present under PULP_DEV_BUILD=ON as the control).
add_test(NAME cmake-ui-script-embed
    COMMAND ${CMAKE_COMMAND}
        -DPULP_UI_SCRIPT_EMBED_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/ui-script-embed
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ui_script_embed.cmake)
set_tests_properties(cmake-ui-script-embed PROPERTIES
    LABELS "cmake;view;scripted-ui;embed"
    # Two throwaway configures plus two three-file builds; the budget covers
    # compiler detection on a cold runner.
    TIMEOUT 300)

# PULP_DEAD_STRIP_PLUGINS and the per-module PULP_DEAD_STRIP property each
# remove -dead_strip from an Apple plug-in module's link; the default keeps it.
add_test(NAME cmake-plugin-dead-strip-switch
    COMMAND ${CMAKE_COMMAND}
        -DPULP_DEAD_STRIP_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-dead-strip-switch
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_dead_strip_switch.cmake)
set_tests_properties(cmake-plugin-dead-strip-switch PROPERTIES
    LABELS "cmake;plugin;packaging"
    # Three throwaway configures, each paying C compiler detection.
    TIMEOUT 180)
# PULP_DEV_SHARED_UI: a module links its adapter statically and the Pulp
# libraries through the shared runtime dylib, loads, and runs; the option-off
# control links statically. Also covers the link helper's refusals.
add_test(NAME cmake-dev-shared-ui
    COMMAND ${CMAKE_COMMAND}
        -DPULP_DEV_SHARED_TEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/dev-shared-ui
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_dev_shared_ui.cmake)
set_tests_properties(cmake-dev-shared-ui PROPERTIES
    LABELS "cmake;plugin;packaging"
    # Three throwaway configure + build passes of five C files each.
    TIMEOUT 180)
set_tests_properties(cmake-standalone-document-types PROPERTIES
    LABELS "cmake;app;standalone;plist"
    # Runs in ~1.5s warm; the budget covers three throwaway project configures
    # on macOS, each paying compiler detection on a cold CI runner.
    TIMEOUT 180)

# Engine selection negative contracts run under `cmake -P`: they exercise the
# real module's fail-fast validation without requiring an invalid full build or
# access to a second host OS.
add_test(NAME cmake-js-engine-selection
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_js_engine_selection.cmake)
set_tests_properties(cmake-js-engine-selection PROPERTIES
    LABELS "cmake;view;js-engine"
    TIMEOUT 30)

# AUv3 entitlement templates render per engine under `cmake -P`: QuickJS gets
# no JIT or library-validation entitlement, V8/JSC get allow-jit only, and
# allow-unsigned-executable-memory never appears.
add_test(NAME cmake-auv3-entitlements
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_auv3_entitlements.cmake)
set_tests_properties(cmake-auv3-entitlements PROPERTIES
    LABELS "cmake;auv3;entitlements;security"
    TIMEOUT 30)

# A plug-in that declares no PERMISSIONS gets the same plists and entitlements
# as before. Configure-only, against stand-in SDK targets.
if(APPLE)
    add_test(NAME cmake-plugin-permissions-defaults
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-permissions-defaults
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_permissions_defaults.cmake)
    set_tests_properties(cmake-plugin-permissions-defaults PROPERTIES
        LABELS "cmake;auv3;entitlements;security"
        TIMEOUT 120)
    add_test(NAME cmake-plugin-permissions-declared-formats
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-permissions-declared-formats
            -DPART=formats
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_permissions_declared.cmake)
    set_tests_properties(cmake-plugin-permissions-declared-formats PROPERTIES
        LABELS "cmake;auv3;entitlements;security"
        TIMEOUT 120)
    add_test(NAME cmake-plugin-permissions-declared-variants
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-permissions-declared-variants
            -DPART=variants
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_permissions_declared.cmake)
    set_tests_properties(cmake-plugin-permissions-declared-variants PROPERTIES
        LABELS "cmake;auv3;entitlements;security"
        TIMEOUT 120)
    add_test(NAME cmake-plugin-permissions-declared-refusals
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-permissions-declared-refusals
            -DPART=refusals
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_permissions_declared.cmake)
    set_tests_properties(cmake-plugin-permissions-declared-refusals PROPERTIES
        LABELS "cmake;auv3;entitlements;security"
        TIMEOUT 120)
    add_test(NAME cmake-plugin-permissions-declared-cleanup
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-permissions-declared-cleanup
            -DPART=cleanup
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_permissions_declared.cmake)
    set_tests_properties(cmake-plugin-permissions-declared-cleanup PROPERTIES
        LABELS "cmake;auv3;entitlements;security"
        TIMEOUT 120)
endif()

# A sealed V8 provider's manifest consumer_defines reach v8::v8, and a manifest
# that cannot supply them fails configure. Each case configures a throwaway
# LANGUAGES NONE project against the real FindV8.cmake and a fixture provider,
# so no V8 download or compiler is needed.
add_test(NAME cmake-v8-consumer-defines
    COMMAND ${CMAKE_COMMAND}
        "-DPULP_TEST_GENERATOR=${CMAKE_GENERATOR}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_v8_consumer_defines.cmake)
set_tests_properties(cmake-v8-consumer-defines PROPERTIES
    LABELS "cmake;view;js-engine"
    TIMEOUT 120)

# ARM64EC selects the scalar SIMD backend. The detection runs under `cmake -P`
# against the real module, so every host checks the ARM64EC, ARM64 and x64
# classifications without a Windows ARM64EC toolchain.
add_test(NAME pulp-simd-arm64ec-detect
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_simd_support.cmake)
set_tests_properties(pulp-simd-arm64ec-detect PROPERTIES
    LABELS "cmake;simd"
    TIMEOUT 30)

# The project-wide ARM64EC switch must reach C-only dependencies, while ARM64X
# remains a mixed image and must not be forced into EC.
add_test(NAME pulp-windows-arm64ec-compiler-contract
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_windows_arm64ec.cmake)
set_tests_properties(pulp-windows-arm64ec-compiler-contract PROPERTIES
    LABELS "cmake;windows;arm64ec"
    TIMEOUT 30)

add_test(NAME pulp-windows-target-arch
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_windows_target_arch.cmake)
set_tests_properties(pulp-windows-target-arch PROPERTIES
    LABELS "cmake;windows;packaging"
    TIMEOUT 30)

# The platform a source install stamps: the real install-time script, run
# under `cmake -P` for every target's OS/architecture, so a name the script
# refuses fails here rather than in a native Intel or Android install.
add_test(NAME pulp-source-install-platform
    COMMAND ${CMAKE_COMMAND} -DPULP_TEST_SCRATCH_DIR=${CMAKE_CURRENT_BINARY_DIR} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_source_install_platform.cmake)
set_tests_properties(pulp-source-install-platform PROPERTIES
    LABELS "cmake;packaging"
    TIMEOUT 60)

add_test(NAME pulp-gpu-provider-decision
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_gpu_provider_decision.cmake)
set_tests_properties(pulp-gpu-provider-decision PROPERTIES
    LABELS "cmake;gpu;provider"
    TIMEOUT 30)

add_test(NAME pulp-windows-gpu-provider-fail-closed
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_windows_gpu_provider_fail_closed.cmake)
set_tests_properties(pulp-windows-gpu-provider-fail-closed PROPERTIES
    LABELS "cmake;windows;gpu;provider"
    TIMEOUT 30)

# The Linux CLI's Scene3D archives need a render/scene rescan without placing
# the higher-level recipe archive in that group. The latter depends back through
# view and gpu-audio, which makes CMake reject the generated target graph.
add_test(NAME cmake-cli-gpu-probe-link-group
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli-gpu-probe-link-group
        "-DPULP_GENERATOR=${CMAKE_GENERATOR}"
        "-DPULP_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
        "-DPULP_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
        "-DPULP_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_cli_gpu_probe_link_group.cmake)
set_tests_properties(cmake-cli-gpu-probe-link-group PROPERTIES
    LABELS "cmake;cli;gpu;scene3d;link"
    TIMEOUT 30)

# The iOS-only public helper bypasses pulp_add_plugin(), but its AUv3 target
# still carries the ordinary production control-shipping declaration.
add_test(NAME cmake-ios-auv3-control-shipping
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/ios-auv3-control-shipping
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_auv3_control_shipping.cmake)

# pulp_add_ios_auv3(... UI <package>): attaches the package, refuses a missing
# package, shared runtime libraries and a Vellum SDK without an iOS slice, and
# leaves the extension unchanged when UI is absent.
add_test(NAME cmake-ios-auv3-ui-package
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/ios-auv3-ui-package
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ios_auv3_ui_package.cmake)
set_tests_properties(cmake-ios-auv3-control-shipping PROPERTIES
    LABELS "cmake;ios;auv3;control"
    TIMEOUT 30)
# The macOS AUv3 container's control-shipping scan reads the embedded framework
# and appex, so the Ninja graph must order it after the embed steps.
if(APPLE)
    set(_pulp_auv3_scan_order_ninja "")
    if(CMAKE_GENERATOR MATCHES "Ninja")
        set(_pulp_auv3_scan_order_ninja "${CMAKE_MAKE_PROGRAM}")
    endif()
    add_test(NAME cmake-auv3-host-scan-order
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/auv3-host-scan-order
            "-DNINJA=${_pulp_auv3_scan_order_ninja}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_auv3_host_scan_order.cmake)
    set_tests_properties(cmake-auv3-host-scan-order PROPERTIES
        LABELS "cmake;auv3;control"
        TIMEOUT 60
        SKIP_RETURN_CODE 77
        SKIP_REGULAR_EXPRESSION "SKIPPED: cmake-auv3-host-scan-order needs ninja")
    # The same check under a build directory deep enough that the scan edge's
    # COMMAND runs to several thousand characters: the edge is read whole, not
    # through a fixed-length window.
    string(REPEAT "deep-fixture-directory/" 12 _pulp_auv3_scan_order_deep)
    add_test(NAME cmake-auv3-host-scan-order-long-path
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/auv3-host-scan-order-long/${_pulp_auv3_scan_order_deep}fixture
            "-DNINJA=${_pulp_auv3_scan_order_ninja}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_auv3_host_scan_order.cmake)
    set_tests_properties(cmake-auv3-host-scan-order-long-path PROPERTIES
        LABELS "cmake;auv3;control"
        TIMEOUT 60
        SKIP_RETURN_CODE 77
        SKIP_REGULAR_EXPRESSION "SKIPPED: cmake-auv3-host-scan-order needs ninja")
    # A bundle that embeds another image carries that image's notices.
    add_test(NAME cmake-notices-embedded-bundles
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/notices-embedded-bundles
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_notices_embedded_bundles.cmake)
    set_tests_properties(cmake-notices-embedded-bundles PROPERTIES
        LABELS "cmake;auv3;ship" TIMEOUT 120)
endif()
# Toggling pulp_add_binary_data(COMPRESS) in an existing Makefile build dir
# regenerates the embedded source without a clean reconfigure.
add_test(NAME cmake-pulp-add-binary-data-compress-toggle
    COMMAND ${CMAKE_COMMAND} -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_add_binary_data_compress_toggle.cmake)
set_tests_properties(cmake-pulp-add-binary-data-compress-toggle PROPERTIES
    LABELS "cmake;binary-data"
    TIMEOUT 120)
# pulp_add_binary_data Python encoder smoke — guards the fix
# (legacy CMake hex loop was O(n²) and pinned cmake configure for 10–22
# minutes on a 1 MB asset). Verifies the encoder's output ABI, mtime
# advance on every run (required for `add_custom_command` build-system
# correctness), and regeneration on input change. Runs under `cmake -P`
# so it works on every platform without building the Pulp tree.
add_test(NAME cmake-pulp-add-binary-data-encoder
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_add_binary_data_encoder.cmake)
set_tests_properties(cmake-pulp-add-binary-data-encoder PROPERTIES
    # `slow`: runs `cmake -P` which spawns a CMake interpreter
    # to encode a synthetic 1 MB asset; consistently 4-5 sec wall on
    # all three platforms. Excluded from fast-CI.
    LABELS "cmake;binary-data;issue-898;slow"
    TIMEOUT 60)
# Windows FetchContent base-dir smoke — guards the WebGPU prebuilt
# subbuild path from exceeding MSBuild's MAX_PATH limit in deep Actions
# workspaces. Runs under `cmake -P`, so it does not need a Windows host.
add_test(NAME cmake-fetchcontent-base-dir
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_fetchcontent_base_dir.cmake)
set_tests_properties(cmake-fetchcontent-base-dir PROPERTIES
    LABELS "cmake;fetchcontent;windows;issue-4039"
    TIMEOUT 30)
add_test(NAME cmake-install-skia-tree-native-path
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_install_skia_tree_native_path.cmake)
set_tests_properties(cmake-install-skia-tree-native-path PROPERTIES
    LABELS "cmake;install;windows"
    TIMEOUT 60)
# wgpu-native runtime archives are used only when their SHA-256 matches the
# manifest pin: a wrong digest, a tampered shared cache, or a download under
# FETCHCONTENT_FULLY_DISCONNECTED is refused. file:// fixtures, no network.
add_test(NAME cmake-wgpu-native-pin
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_wgpu_native_pin.cmake)
set_tests_properties(cmake-wgpu-native-pin PROPERTIES
    LABELS "cmake;fetchcontent;deps"
    TIMEOUT 60)
# IMPLEMENTATION LINT ONLY — deliberately not the runtime proof.
#
# This reads the TEXT of PulpWebGpuImportedTarget.cmake and asserts the
# fail-fast check and copy rule are still written there. It is cheap and it
# catches an accidental deletion, but it cannot tell you whether an installed
# SDK exposes icudtl.dat, whether the staging helper is invoked for any format
# target, or whether anything reached a bundle. The behavioral proof of all
# three is cmake-installed-sdk-runtime-staging below, which builds a real
# consumer against a real installed SDK. Do not cite this test as evidence that
# shipped bundles carry their sidecars.
add_test(NAME cmake-windows-skia-runtime-sidecar
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_windows_skia_runtime_sidecar.cmake)
set_tests_properties(cmake-windows-skia-runtime-sidecar PROPERTIES
    LABELS "cmake;sdk;skia;windows;runtime;lint"
    TIMEOUT 30)

# SOURCE LINT: every format helper that produces a loadable module/app calls
# pulp_stage_runtime_dependencies(). Needed because the helper is
# consumer-only — in a Pulp source build the `if(COMMAND ...)` guard around
# every call site is false, so a format that forgets the call configures,
# builds and tests clean here and only breaks in a downstream bundle.
add_test(NAME cmake-runtime-staging-call-sites
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_runtime_staging_call_sites.cmake)
set_tests_properties(cmake-runtime-staging-call-sites PROPERTIES
    LABELS "cmake;sdk;runtime;lint"
    TIMEOUT 30)

# Behavioral unit proof for non-wgpu runtime sidecars registered by target.
# A tiny Standalone app and plug-in module each receive and verify the same
# imported runtime file through PulpRuntimeStaging's shared registry.
add_test(NAME cmake-registered-runtime-staging
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_registered_runtime_staging.cmake)
set_tests_properties(cmake-registered-runtime-staging PROPERTIES
    LABELS "cmake;sdk;runtime;bundle"
    TIMEOUT 120)

# Configure-only proof for CLI Vellum staging. A fake SDK and otool output keep
# this focused on install-code generation and target rpaths without a Vellum
# SDK or GPU.
add_test(NAME cmake-cli-vellum-runtime-staging
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_cli_vellum_runtime_staging.cmake)
set_tests_properties(cmake-cli-vellum-runtime-staging PROPERTIES
    LABELS "cmake;sdk;runtime;bundle;cli"
    TIMEOUT 60)

# Installed-SDK consumer: the wgpu-native runtime is staged (and expected by
# the staged-runtime check) exactly when the exported Pulp::render links it,
# read from the IMPORTED target's INTERFACE_LINK_LIBRARIES. Covers the Skia-off
# SDK (staged) and the Skia-on SDK (not staged) against a fake SDK prefix.
add_test(NAME cmake-installed-wgpu-runtime-staging
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_installed_wgpu_runtime_staging.cmake)
set_tests_properties(cmake-installed-wgpu-runtime-staging PROPERTIES
    LABELS "cmake;sdk;runtime;bundle"
    PASS_REGULAR_EXPRESSION "installed_wgpu_runtime_staging_verified=skia-off,skia-on"
    TIMEOUT 120)

# Installed SDK consumers expose the renderer as Pulp::render (capital P).
# Keep a focused fixture for the target-name/provider lookup so a source-build
# target alias cannot hide a regression in downstream runtime staging.
add_test(NAME cmake-installed-render-runtime-staging
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_installed_render_runtime_staging.cmake)
set_tests_properties(cmake-installed-render-runtime-staging PROPERTIES
    LABELS "cmake;sdk;runtime;bundle;provider"
    TIMEOUT 120)

if(APPLE AND Python3_EXECUTABLE)
    add_test(NAME cmake-macos-bundle-otool
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_macos_bundle_otool.py
            ${CMAKE_COMMAND} ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-macos-bundle-otool PROPERTIES
        LABELS "cmake;sdk;runtime;bundle;macos"
        TIMEOUT 120)
endif()

if(APPLE)
    add_test(NAME cmake-macho-linked-runtime-staging
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_macho_linked_runtime_staging.cmake)
    set_tests_properties(cmake-macho-linked-runtime-staging PROPERTIES
        LABELS "cmake;sdk;runtime;bundle;macos"
        TIMEOUT 120)

    # A plug-in or app built with PULP_JS_ENGINE=v8 carries libv8.dylib, and a
    # build that loses it fails. Uses a stub library, so no V8 download.
    add_test(NAME cmake-v8-bundle-runtime
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_v8_bundle_runtime.cmake)
    set_tests_properties(cmake-v8-bundle-runtime PROPERTIES
        LABELS "cmake;js-engine;runtime;bundle;macos"
        TIMEOUT 120)
endif()

# SOURCE LINT: every macOS plug-in bundle helper writes Contents/PkgInfo, so a
# produced bundle is declared a package rather than a browsable folder. Needed
# because the omission is invisible from inside the build — a bundle missing
# PkgInfo links, loads, validates and hosts identically, and differs only in
# Finder — so a format that forgets it ships that way unnoticed.
add_test(NAME cmake-bundle-pkginfo-call-sites
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_bundle_pkginfo_call_sites.cmake)
set_tests_properties(cmake-bundle-pkginfo-call-sites PROPERTIES
    LABELS "cmake;sdk;bundle;lint"
    TIMEOUT 30)

# Installed-SDK runtime-sidecar proof (WAH-3). Installs this build as an SDK,
# configures and BUILDS tools/validation/sdk-smoke against it with Standalone +
# VST3 + CLAP, and lets the SDK's own pulp_verify_runtime_dependencies_staged()
# POST_BUILD check assert the sidecars exist beside each produced module. On
# Windows that includes Skia's icudtl.dat; elsewhere it is the wgpu-native
# runtime — the invocation plumbing under test breaks platform-independently,
# and a `_WIN32`-only test would never run on Pulp's required macOS gate.
#
# Installed static libraries from an instrumented producer retain references
# to the sanitizer/coverage runtime. External consumer fixtures must therefore
# use the producer's instrumentation at link time. Keep this shared with the
# Timeline SDK consumer below so every real installed-SDK proof models that
# requirement consistently.
set(_sdk_consumer_instrumentation_compile_flags
    ${PULP_SANITIZER_COMPILE_FLAGS}
    ${PULP_COVERAGE_COMPILE_FLAGS})
set(_sdk_consumer_instrumentation_link_flags
    ${PULP_SANITIZER_LINK_FLAGS}
    ${PULP_COVERAGE_LINK_FLAGS})
string(JOIN " " _sdk_consumer_instrumentation_compile_flags
    ${_sdk_consumer_instrumentation_compile_flags})
string(JOIN " " _sdk_consumer_instrumentation_link_flags
    ${_sdk_consumer_instrumentation_link_flags})

add_test(NAME cmake-installed-sdk-runtime-staging
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DPULP_PARENT_BUILD_TYPE=$<CONFIG>
        "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
        "-DPULP_PARENT_BUILD_WEBVIEW=${PULP_BUILD_WEBVIEW}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_C_FLAGS=${CMAKE_C_FLAGS}"
        "-DPULP_PARENT_OBJCXX_FLAGS=${CMAKE_OBJCXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DPULP_PARENT_SHARED_LINKER_FLAGS=${CMAKE_SHARED_LINKER_FLAGS}"
        "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
        "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
        "-DPULP_PARENT_GPU_AUDIO_HAS_VELLUM_D15=${PULP_GPU_AUDIO_HAS_VELLUM_D15}"
        -DPULP_PARENT_GPU_AUDIO_AVAILABLE=$<BOOL:$<TARGET_EXISTS:pulp-gpu-audio>>
        "-DPULP_PARENT_GPU_AUDIO_VELLUM_RUNTIME_NAME=${PULP_GPU_AUDIO_VELLUM_RUNTIME_NAME}"
        "-DPULP_PARENT_GPU_AUDIO_VELLUM_NOTICE_DIR=${PULP_GPU_AUDIO_VELLUM_NOTICE_DIR}"
        "-DPULP_PARENT_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE=${PULP_GPU_AUDIO_VELLUM_D15_RELEASE_ELIGIBLE}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_installed_sdk_runtime_staging.cmake)
set_tests_properties(cmake-installed-sdk-runtime-staging PROPERTIES
    LABELS "cmake;sdk;skia;windows;runtime;slow"
    TIMEOUT 1800)

# The WebView backend edge in the installed export must use the `Pulp::`
# namespace. The export file is generated at configure time, so this check
# needs no build and runs whenever the composition has WebView enabled.
if(PULP_BUILD_WEBVIEW)
    add_test(NAME cmake-view-webview-backend-export-namespace
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_view_webview_backend_export_namespace.cmake)
    set_tests_properties(cmake-view-webview-backend-export-namespace PROPERTIES
        LABELS "cmake;sdk;install")
endif()

# In a tree whose UI comes from Vellum, every catch-discovered test executable
# `all` builds must have been built: one that fails to compile or link there
# would otherwise show only as Not Run (tools/cmake/PulpTestsAllBuilt.cmake).
include("${CMAKE_SOURCE_DIR}/tools/cmake/PulpTestsAllBuilt.cmake")
pulp_tests_all_built_generate("${PULP_TESTS_ALL_BUILT_LIST}")
if(PULP_UI_FROM_VELLUM_IN_TREE)
    pulp_register_tests_all_built()
endif()
# End to end on a small project with the real catch_discover_tests(): the list,
# the verdict before and after building all, and a link that breaks (any mode).
# Catch.cmake is in the fetched source's extras/, or next to an installed
# package's config.
find_file(PULP_CATCH_CMAKE Catch.cmake
    PATHS "${Catch2_SOURCE_DIR}/extras" "${Catch2_DIR}" NO_DEFAULT_PATH)
if(Python3_Interpreter_FOUND AND PULP_CATCH_CMAKE)
    add_test(NAME tests-all-built-collect
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/tests-all-built-collect
            "-DCATCH_CMAKE=${PULP_CATCH_CMAKE}"
            "-DPYTHON=${Python3_EXECUTABLE}"
            "-DGENERATOR=${CMAKE_GENERATOR}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_tests_all_built_collect.cmake)
    set_tests_properties(tests-all-built-collect PROPERTIES LABELS "cmake" TIMEOUT 120)
endif()

# GPU-audio option combinations that cannot build are refused at configure
# (tools/cmake/PulpGpuAudioProviderIdentity.cmake), and only those.
add_test(NAME cmake-gpu-audio-option-combinations
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/gpu-audio-option-combinations
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_gpu_audio_option_combinations.cmake)
set_tests_properties(cmake-gpu-audio-option-combinations PROPERTIES
    LABELS "cmake;gpu-audio" TIMEOUT 60)

# The GPU-audio boundary suite compiles its provider cases and registers their
# ownership ctest under one condition (gpu_boundary_provider_cases.cmake).
add_test(NAME cmake-gpu-boundary-provider-cases
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_gpu_boundary_provider_cases.cmake)
set_tests_properties(cmake-gpu-boundary-provider-cases PROPERTIES
    LABELS "cmake;gpu-audio" TIMEOUT 60)

# Installed GPU-audio SDK consumer: compile a minimal CLAP plugin against the
# exported transport and custom GpuAudioNode contract.
add_test(NAME cmake-gpu-audio-sdk-consumer
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        "-DNM=${CMAKE_NM}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_gpu_audio_sdk_consumer.cmake)
set_tests_properties(cmake-gpu-audio-sdk-consumer PROPERTIES
    LABELS "cmake;sdk;gpu-audio;clap;slow"
    TIMEOUT 600)
# Install-layout regression: when the SDK is
# installed via `cmake --install`, the Python encoder MUST be bundled
# alongside PulpUtils.cmake so find_package(Pulp) consumers can call
# pulp_add_binary_data without seeing a missing-script error. Runs
# `cmake --install` against this build into a temp prefix and asserts
# both PulpUtils.cmake and scripts/encode_binary_data.py are present.
add_test(NAME cmake-pulp-install-layout
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DPULP_EXPECT_GPU_CLI=$<BOOL:$<TARGET_EXISTS:pulp-cli>>
        -DPULP_EXPECT_RUST_CLI=$<BOOL:$<TARGET_EXISTS:pulp-rust-cli>>
        -DPULP_HAS_VELLUM=$<BOOL:$<TARGET_EXISTS:pulp-vellum>>
        -DPULP_HAS_VELLUM_AUDIO=$<BOOL:$<TARGET_EXISTS:pulp-vellum-audio>>
        -DPULP_HAS_VELLUM_COMPONENTS=$<BOOL:$<TARGET_EXISTS:pulp-vellum-components>>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_install_layout.cmake)
set_tests_properties(cmake-pulp-install-layout PROPERTIES
    # `slow`: runs `cmake --install` from this build into a
    # temp prefix and inspects the staged layout. Cheap on warm builds
    # but pays a configure-amortised cost — pull it out of fast-CI.
    LABELS "cmake;binary-data;issue-905;slow"
    TIMEOUT 120)

add_test(NAME cmake-pulp-gpu-recipe-catalog-install-layout
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_gpu_recipe_catalog_install_layout.cmake)
set_tests_properties(cmake-pulp-gpu-recipe-catalog-install-layout PROPERTIES
    LABELS "cmake;gpu;install")

# Installed Creative Timeline Engine consumer. The fixture requests the
# optional project-package component, so a package-stripped SDK correctly omits
# this consumer while the compile-out gate proves that requesting the missing
# component fails.
if(PULP_ENABLE_PROJECT_PACKAGE)
    add_test(NAME cmake-timeline-sdk-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_timeline_sdk_consumer.cmake)
    set_tests_properties(cmake-timeline-sdk-consumer PROPERTIES
        LABELS "cmake;sdk;timeline;slow"
        TIMEOUT 180)
endif()

# The installed SDK carries the RT allocation probe: an outside project finds
# Pulp with COMPONENTS rt-allocation-probe, links it into a test executable and
# counts its own allocations.
if(TARGET pulp-rt-allocation-probe)
    pulp_test_retired_in_vellum_mode(cmake-rt-allocation-probe-sdk-consumer _pulp_retired)
    if(NOT _pulp_retired)
        add_test(NAME cmake-rt-allocation-probe-sdk-consumer
            COMMAND ${CMAKE_COMMAND}
                -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
                "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
                "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
                "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
                "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
                "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_rt_allocation_probe_sdk_consumer.cmake)
        set_tests_properties(cmake-rt-allocation-probe-sdk-consumer PROPERTIES
            LABELS "cmake;sdk"
            PULP_SELECT_WITH_TARGETS "pulp-sdk-install-dependencies"
            RESOURCE_LOCK pulp_sdk_install
            COST 60
            TIMEOUT 600)
    endif()
endif()

if(TARGET pulp-host)
    add_test(NAME cmake-spectral-asset-morph-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_spectral_asset_morph_consumer.cmake)
    set_tests_properties(cmake-spectral-asset-morph-consumer PROPERTIES
        LABELS "cmake;sdk;host;spectral;slow" TIMEOUT 300)
endif()

# Installed-SDK spectral resynthesis consumer: analysis -> stage -> synthesis
# and a single decoded stream -> synthesis at a non-dividing hop through the
# routed graph, with geometry, latency, tail, stream end, partition and
# reconstruction checks plus planted geometry and stream-end mutations that
# must fail.
if(TARGET pulp-host)
    add_test(NAME cmake-spectral-resynthesis-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_spectral_resynthesis_consumer.cmake)
    set_tests_properties(cmake-spectral-resynthesis-consumer PROPERTIES
        LABELS "cmake;sdk;host;spectral;slow" TIMEOUT 300)
endif()

# Installed-SDK consumer of the offline canonical spectral-frame codec. This
# stages the producer's export, configures the external example through
# find_package(Pulp COMPONENTS signal), and runs its exact roundtrip plus
# planted profile and analyzed-frame chronology rejection controls.
if(TARGET pulp-signal)
    add_test(NAME cmake-spectral-frame-codec-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_spectral_frame_codec_consumer.cmake)
    set_tests_properties(cmake-spectral-frame-codec-consumer PROPERTIES
        LABELS "cmake;sdk;signal;spectral;slow"
        TIMEOUT 180)
endif()

# Installed-SDK consumer of the audio displays: a design-imported meter is a
# real Meter after the explicit registration the installed SDK documents, and
# register_audio_widgets is in the installed archive and the consumer image.
pulp_test_retired_in_vellum_mode(cmake-view-audio-sdk-consumer _pulp_retired)
if(TARGET pulp-view-audio AND PULP_ENABLE_DESIGN_IMPORT AND NOT _pulp_retired)
    add_test(NAME cmake-view-audio-sdk-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            "-DPULP_NM=${CMAKE_NM}"
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
            "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
            "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
            "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
            "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
            "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_view_audio_sdk_consumer.cmake)
    # The required macOS gate runs it; elsewhere it rides the slow lane with
    # the other installed-SDK builds until a fast install there is measured.
    set(_view_audio_sdk_consumer_labels "cmake;sdk;view;data-display")
    if(NOT APPLE)
        list(APPEND _view_audio_sdk_consumer_labels slow)
    endif()
    set_tests_properties(cmake-view-audio-sdk-consumer PROPERTIES
        LABELS "${_view_audio_sdk_consumer_labels}"
        PULP_SELECT_WITH_TARGETS "pulp-sdk-install-dependencies"
        RESOURCE_LOCK pulp_sdk_install
        COST 60
        TIMEOUT 600)
endif()

# What does adopting ONE piece of Pulp cost an outside project? Stages an
# install, then configures two independent consumers against the prefix: an
# ordinary one that must pass (the positive control, which also reports which
# excluded dependencies this SDK could realize at all) and a DSP-only one whose
# link closure is held to the clean-consumer contract.
#
# Violations are recorded in test/fixtures/clean_consumer/exclusion_policy.cmake
# together with the edge that carries each one, and this gate holds that record
# in both directions: a new violation fails, and a recorded violation that is no
# longer reachable also fails so the record cannot outlive its subject. The
# record is currently empty, so the baseline forgives nothing and this runs as
# the contract itself; PULP_CLEAN_CONSUMER_STRICT=ON asserts the same thing with
# the baseline mechanism bypassed entirely.
add_test(NAME cmake-clean-consumer-fixture
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
        "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
        "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
        "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        "-DPULP_CLEAN_CONSUMER_STRICT=${PULP_CLEAN_CONSUMER_STRICT}"
        "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
        "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_clean_consumer_fixture.cmake)
set_tests_properties(cmake-clean-consumer-fixture PROPERTIES
    # `slow`: stages a full `cmake --install` and configures plus builds two
    # external projects against it. Same cost class as the other installed-SDK
    # proofs beside it, which carry the same label.
    LABELS "cmake;sdk;modularity;slow"
    TIMEOUT 900)

# The auditor behind that fixture, proven over synthetic targets. `slow` takes
# the fixture itself off the fast gate, so without this the instrument would
# reach the required lane unexercised and a `clean` verdict from it would rest
# on nothing. This configures a NONE-language project in about a second and
# carries no label that excludes it, so the fast gate still holds the part that
# can silently rot: LINK_ONLY traversal, and the unenforceable-vs-clean
# distinction that keeps a narrow SDK from scoring a free pass.
add_test(NAME cmake-clean-consumer-auditor-selftest
    COMMAND ${CMAKE_COMMAND}
        -S ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/clean_consumer/selftest
        -B ${CMAKE_CURRENT_BINARY_DIR}/clean-consumer-auditor-selftest
        "-DPULP_CLEAN_CONSUMER_CLOSURE_MODULE=${CMAKE_SOURCE_DIR}/tools/cmake/PulpConsumerClosure.cmake")
set_tests_properties(cmake-clean-consumer-auditor-selftest PROPERTIES
    LABELS "cmake;sdk;modularity"
    TIMEOUT 120)

# Installed inspector component consumer. This compiles the public headers,
# links the complete desktop inspector composition through find_package(Pulp),
# and executes the result outside the source tree. The fixture requires the UI
# runtime, which is deliberately absent from headless GPU-off builds.
if(PULP_ENABLE_INSPECTOR)
    if(APPLE AND PULP_ENABLE_GPU AND NOT IOS AND NOT PULP_IOS)
        pulp_test_retired_in_vellum_mode(cmake-control-sdk-consumer _pulp_retired)
        if(NOT _pulp_retired)
            add_test(NAME cmake-control-sdk-consumer
                COMMAND ${CMAKE_COMMAND}
                    -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
                    "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                    "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
                    "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
                    "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
                    "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
                    "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
                    "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_sdk_consumer.cmake)
            # The installed control Standalone's runtime evaluator registers only
            # when its generated factory installs the script-inspector bridge, so
            # this test is also that install's end-to-end coverage.
            set_tests_properties(cmake-control-sdk-consumer PROPERTIES
                LABELS "cmake;sdk;inspect;control;headless;runtime-eval"
                PULP_SELECT_WITH_TARGETS
                    "pulp-sdk-install-dependencies;pulp-test-control-broker-daemon"
                RESOURCE_LOCK pulp_sdk_install
                COST 60
                TIMEOUT 300)
        endif()
    endif()

    # Runs in every inspector build that exports the archive. With GPU off it is
    # the coverage of the selective header install that build takes.
    if(TARGET pulp-inspect-installed-host-runtime AND NOT IOS AND NOT PULP_IOS AND NOT ANDROID)
        add_test(NAME cmake-installed-host-runtime-consumer
            COMMAND ${CMAKE_COMMAND}
                -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
                "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
                "-DPULP_PARENT_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
                "-DPULP_PARENT_CXX_FLAGS=${CMAKE_CXX_FLAGS}"
                "-DPULP_PARENT_EXE_LINKER_FLAGS=${CMAKE_EXE_LINKER_FLAGS}"
                "-DPULP_PARENT_SANITIZER=${PULP_SANITIZER}"
                "-DPULP_PARENT_INSTRUMENTATION_CXX_FLAGS=${_sdk_consumer_instrumentation_compile_flags}"
                "-DPULP_PARENT_INSTRUMENTATION_LINKER_FLAGS=${_sdk_consumer_instrumentation_link_flags}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_installed_host_runtime_consumer.cmake)
        set_tests_properties(cmake-installed-host-runtime-consumer PROPERTIES
            LABELS "cmake;sdk;inspect;control;headless"
            # The test installs the whole SDK, so a targeted build needs its archives.
            PULP_SELECT_WITH_TARGETS "pulp-sdk-install-dependencies"
            RESOURCE_LOCK pulp_sdk_install
            COST 30)
    endif()

    add_test(NAME cmake-control-host-catalog-transaction
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_host_catalog_transaction.cmake)
    set_tests_properties(cmake-control-host-catalog-transaction PROPERTIES
        LABELS "cmake;control;installer;security"
        TIMEOUT 30)

    add_test(NAME cmake-control-host-install-prefix
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_host_install_prefix.cmake)
    set_tests_properties(cmake-control-host-install-prefix PROPERTIES
        LABELS "cmake;control;installer"
        TIMEOUT 120)

    # pulp_add_plugin keys a Standalone's control capabilities on this property,
    # so an installed SDK must export it with the build tree's value.
    if(TARGET pulp-inspect-standalone-runtime)
        get_target_property(_pulp_control_composition
            pulp-inspect-standalone-runtime PULP_CONTROL_STANDALONE_COMPOSITION)
        add_test(NAME cmake-control-composition-export
            COMMAND ${CMAKE_COMMAND}
                -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
                -DEXPECTED=${_pulp_control_composition}
                "-DVELLUM_UI=${PULP_UI_FROM_VELLUM_IN_TREE}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_composition_export.cmake)
        set_tests_properties(cmake-control-composition-export PROPERTIES
            LABELS "cmake;sdk;control"
            TIMEOUT 30)
        unset(_pulp_control_composition)
    endif()

endif()

# Min-OS floor propagation to find_package(Pulp) consumers. PulpMinOs.cmake must
# pin the consumer's deployment target when it runs AFTER project() (where the
# target is a DEFINED-but-empty cache entry), not only when it runs before
# Pulp's own project(). Without this, a plugin built against the installed SDK
# silently inherits the build host's OS floor. Standalone `cmake -P` — no build
# dir needed; asserts the correct per-host outcome (macOS deployment target /
# Windows _WIN32_WINNT / Linux glibc floor).
add_test(NAME cmake-pulp-minos-consumer-pin
    COMMAND ${CMAKE_COMMAND}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_minos_consumer_pin.cmake)
set_tests_properties(cmake-pulp-minos-consumer-pin PROPERTIES
    LABELS "cmake;min-os"
    TIMEOUT 60)
add_test(NAME cmake-pulp-minos-linux-arch
    COMMAND ${CMAKE_COMMAND}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_minos_linux_arch.cmake)
set_tests_properties(cmake-pulp-minos-linux-arch PROPERTIES
    LABELS "cmake;min-os;linux"
    TIMEOUT 60)
# The one Skia-supplies-Dawn decision core/render and the link-floor fixtures
# read: wgpu-native is linked exactly when Skia's Dawn archive is absent.
add_test(NAME cmake-pulp-skia-dawn-provider
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/skia-dawn-provider
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_skia_dawn_provider.cmake)
set_tests_properties(cmake-pulp-skia-dawn-provider PROPERTIES
    LABELS "cmake;render;link-contract"
    TIMEOUT 120)
if(APPLE)
    add_test(NAME cmake-pulp-macos-archive-floor
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/macos-archive-floor
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_macos_archive_floor.cmake)
    set_tests_properties(cmake-pulp-macos-archive-floor PROPERTIES
        LABELS "cmake;min-os;macos;prebuilt"
        TIMEOUT 60)

    # Compile the std::format call shape used by runtime/log.hpp at the declared
    # floor against the active SDK. Apple has changed the floating-point
    # std::to_chars availability annotation across SDK releases; this catches a
    # stale floor before a normal translation unit fails deep in libc++.
    add_test(NAME cmake-pulp-macos-libcxx-floor
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_macos_libcxx_floor.sh
            ${CMAKE_SOURCE_DIR}
            ${CMAKE_OSX_SYSROOT})
    set_tests_properties(cmake-pulp-macos-libcxx-floor PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "cmake;min-os;macos;compile"
        TIMEOUT 60)
endif()
# Install-layout regression for format helper sources used by
# PulpAuv3.cmake / PulpPluginFormats.cmake from _PULP_FORMAT_SOURCE_DIR.
# Without au_view_controller_mac.mm in the installed SDK, downstream
# pulp_add_plugin(FORMATS AUv3 ...) builds on macOS fail with a
# missing-source error. The test keeps the installed SDK's AUv3 helper
# source layout aligned with the source-tree build.
# It runs against the staged install tree, not the source checkout, so
# missing install rules fail before a consumer project sees them.
add_test(NAME cmake-pulp-install-format-sources
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_install_format_sources.cmake)
set_tests_properties(cmake-pulp-install-format-sources PROPERTIES
    LABELS "cmake;sdk;auv3;chainer-cross;slow"
    TIMEOUT 120)
# Install-layout regression for optional MIDI tuning provider wrapper sources
# used by installed-SDK consumers through pulp_enable_midi_tuning_provider().
add_test(NAME cmake-pulp-install-midi-tuning-sources
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_install_midi_tuning_sources.cmake)
set_tests_properties(cmake-pulp-install-midi-tuning-sources PROPERTIES
    LABELS "cmake;sdk;midi;tuning;slow"
    TIMEOUT 120)
# Install-layout regression for Linux Skia raw_ptr compatibility source used
# by FindSkia.cmake for standalone Skia archives that omit PartitionAlloc.
add_test(NAME cmake-pulp-install-skia-compat-source
    COMMAND ${CMAKE_COMMAND}
        -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_install_skia_compat_source.cmake)
set_tests_properties(cmake-pulp-install-skia-compat-source PROPERTIES
    LABELS "cmake;sdk;skia;linux;slow"
    TIMEOUT 120)
# The shape FindSkia.cmake uses to link Windows objects behind skia::skia must
# survive a check_cxx_source_compiles against it. Runs on every platform.
add_test(NAME cmake-pulp-link-objects-behind-imported
    COMMAND ${CMAKE_COMMAND}
        -DWORK_DIR=${CMAKE_BINARY_DIR}/link-objects-behind-imported
        -DGENERATOR=${CMAKE_GENERATOR}
        -DPLATFORM=${CMAKE_GENERATOR_PLATFORM}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_link_objects_behind_imported.cmake)
set_tests_properties(cmake-pulp-link-objects-behind-imported PROPERTIES
    LABELS "cmake;sdk"
    TIMEOUT 120)
if(MSVC AND PULP_HAS_SKIA)
    # Exceptions thrown by a consumer's library behind the Skia and Dawn archives.
    # The consumer is a Visual Studio project whichever generator builds Pulp.
    add_test(NAME cmake-pulp-windows-std-exceptions
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DWORK_DIR=${CMAKE_BINARY_DIR}/windows-std-exceptions
            -DPLATFORM=${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}
            -DCONFIG=$<CONFIG>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_windows_std_exceptions.cmake)
    set_tests_properties(cmake-pulp-windows-std-exceptions PROPERTIES
        LABELS "cmake;sdk;skia;windows;slow"
        TIMEOUT 900)
endif()
# Skia wasm slice invariants that FindSkia.cmake's EMSCRIPTEN arm depends on:
# Ganesh/WebGL2 entry points present, zero wgpu/Dawn symbols, and libskottie.a
# still unlinkable (undefined skjson::*) so the skottie/sksg exclusion stays
# justified. Skips (77) when no wasm slice is unpacked or llvm-nm is absent.
find_program(PULP_PYTHON3_FOR_TESTS NAMES python3 python)
if(PULP_PYTHON3_FOR_TESTS)
    if(UNIX)
        add_test(NAME agent-hook-paths
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_agent_hook_paths.py)
        set_tests_properties(agent-hook-paths PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
        add_test(NAME clap-preset-library-gate
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_clap_preset_library_gate.py)
        set_tests_properties(clap-preset-library-gate PROPERTIES
            LABELS "tooling;clap"
            TIMEOUT 30)
        add_test(NAME prepush-gate-output
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_gate_output.py)
        set_tests_properties(prepush-gate-output PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
        add_test(NAME prepush-affected-tests
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_affected_tests.py)
        set_tests_properties(prepush-affected-tests PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
        add_test(NAME pr-batch-advisor
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_pr_batch_advisor.py)
        set_tests_properties(pr-batch-advisor PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 60)
        # A gate that cannot run must block, never pass: the hook used to
        # print "internal error" on any exit code above 1 and continue, so a
        # gate that could not find its config reported success.
        add_test(NAME prepush-cannot-measure
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_cannot_measure.py)
        set_tests_properties(prepush-cannot-measure PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
        add_test(NAME prepush-gate-supervisor
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_gate_supervisor.py)
        set_tests_properties(prepush-gate-supervisor PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
        # A local push of a merge from origin/main is logged and, per
        # PULP_REFRESH_PUSH_POLICY, warned about or refused when it is a pure
        # refresh of a PR with no reason to refresh. Fixture repositories and a
        # fake gh cover pure / conflict-resolution / normal pushes, refuse and
        # override, and fail-open on a failing or hanging lookup. Not pr-fast:
        # it builds real repositories and asserts the lookup time budget.
        add_test(NAME prepush-refresh-push
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_refresh_push_check.py)
        set_tests_properties(prepush-refresh-push PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 180)
        # The hook writes one JSON line per push (gates run, skipped or demoted,
        # the bypass knobs, the exit code) to a per-host receipt log, so a CI
        # failure can be traced to a skipped or missed local gate. Real
        # repositories and the real hook; the log is never required to push.
        add_test(NAME prepush-receipt
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_receipt.py)
        set_tests_properties(prepush-receipt PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 180)
        # The pre-push hook's last step refuses a push while any other actor
        # holds a live repair-claim on the branch's open PR (fake gh, no network).
        add_test(NAME prepush-claim-check
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_claim_check.py)
        set_tests_properties(prepush-claim-check PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 60)
        # An auto-merge-armed or queued PR re-based onto main by hand (same PR
        # diff, newer main base) gets an advisory hint; a content change, an
        # unarmed PR, a failing or hanging lookup, and the override stay silent.
        add_test(NAME prepush-queue-rebase-hint
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_queue_rebase_hint.py)
        set_tests_properties(prepush-queue-rebase-hint PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 120)
        # A push that only merges origin/main into the already-pushed head skips
        # the local diff-coverage build; a hand-edited merge, a normal commit,
        # a conflict resolution and any detection error still run it.
        add_test(NAME prepush-merge-only-push
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_merge_only_push.py)
        set_tests_properties(prepush-merge-only-push PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 120)
        # The advisory diff-scoped clang-format gate must never report a missing
        # binary as a formatting failure. Asserts the pre-push, gates.sh and CI
        # wiring keep exit 3 (infrastructure) apart from exit 1 (verdict) and pin
        # the CI binary to the measured-identical clang-format 21.
        add_test(NAME prepush-format-gate-wiring
            COMMAND ${PULP_PYTHON3_FOR_TESTS}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_prepush_format_gate.py)
        set_tests_properties(prepush-format-gate-wiring PROPERTIES
            LABELS "tooling;hooks"
            TIMEOUT 30)
    endif()
    add_test(NAME wasm-skia-slice-invariants
        COMMAND ${PULP_PYTHON3_FOR_TESTS}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_wasm_skia_slice.py)
    set_tests_properties(wasm-skia-slice-invariants PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "cmake;skia;wasm;web"
        TIMEOUT 120)
    add_test(NAME wasm-skia-fetch-mapping
        COMMAND ${PULP_PYTHON3_FOR_TESTS}
            ${CMAKE_SOURCE_DIR}/tools/scripts/verify_wasm_skia_slice.py --self-test)
    set_tests_properties(wasm-skia-fetch-mapping PROPERTIES
        LABELS "cmake;skia;wasm;web"
        TIMEOUT 30)
endif()
# PULP_REQUIRE_GPU_FOR_SDK gate smoke. Two full configures
# in a tmpdir: ON+missing-skia must FAIL, OFF+missing-skia must SUCCEED.
# Tagged `slow` because each configure pays the SDL3 / FetchContent cost.
if(UNIX)
    add_test(NAME cmake-require-gpu-for-sdk
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_require_gpu_for_sdk.sh
                ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-require-gpu-for-sdk PROPERTIES
        LABELS "cmake;sdk;issue-1817;slow"
        TIMEOUT 600)
endif()

add_test(NAME cmake-sdk-provenance-contract
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SRC_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_BINARY_DIR}/test-sdk-provenance-contract
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_sdk_provenance_contract.cmake)
set_tests_properties(cmake-sdk-provenance-contract PROPERTIES
    LABELS "cmake;sdk;provenance"
    TIMEOUT 30)
add_test(NAME cmake-source-install-sha-at-install
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_BINARY_DIR}/test-source-install-sha-at-install
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_source_install_sha.cmake)
set_tests_properties(cmake-source-install-sha-at-install PROPERTIES
    LABELS "cmake;sdk;provenance"
    TIMEOUT 60)
# PULP_PROFILE contract: release seeds the enforced options OFF, refuses a
# contradicting -D, stale cache or cached PULP_DEV_BUILD=ON, and only
# PULP_PROFILE_ALLOW_OVERRIDE (with a warning) lets one through. Eight fixture
# configures with LANGUAGES NONE.
add_test(NAME cmake-build-profile-contract
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SRC_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_BINARY_DIR}/test-build-profile-contract
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_build_profile_contract.cmake)
set_tests_properties(cmake-build-profile-contract PROPERTIES
    LABELS "cmake;sdk;provenance"
    TIMEOUT 120)
# pulp_check_vendored_react_runtime(): stale vendored @pulp/react bundles warn
# (STRICT fails) and name the missing fix; current ones are quiet.
add_test(NAME cmake-pulp-react-runtime-check
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SRC_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_BINARY_DIR}/test-pulp-react-runtime-check
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_react_runtime_check.cmake)
set_tests_properties(cmake-pulp-react-runtime-check PROPERTIES
    LABELS "cmake;sdk"
    TIMEOUT 30)
add_test(NAME cmake-pulp-git-state
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SRC_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_BINARY_DIR}/test-pulp-git-state
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_git_state.cmake)
set_tests_properties(cmake-pulp-git-state PROPERTIES
    LABELS "cmake;sdk;provenance"
    TIMEOUT 30)
# PULP_ENABLE_SWIFT is intentionally retained only as a compatibility/reserved
# option. ON must produce a clear configure warning rather than silently doing
# nothing or implying Swift is globally enabled.
if(UNIX)
    add_test(NAME cmake-swift-option-reserved
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_swift_option_reserved.sh
                ${CMAKE_SOURCE_DIR})
    set_tests_properties(cmake-swift-option-reserved PROPERTIES
        LABELS "cmake;swift;config;slow"
        TIMEOUT 600)
endif()
# retry_git_clone unit test: a partial clone target is
# scrubbed between retries so attempt 2+ re-runs the fetch. Same UNIX block runs
# the ensure_signing_ready.sh doctor test (PATH-shims security/xcrun, hermetic).
if(UNIX)
    add_test(NAME retry-git-clone
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_retry_git_clone.sh)
    set_tests_properties(retry-git-clone PROPERTIES TIMEOUT 30)
    add_test(NAME ensure-signing-ready
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_ensure_signing_ready.sh)
    set_tests_properties(ensure-signing-ready PROPERTIES TIMEOUT 60)
    # contributor_check.sh gates outside contributions on a plain Mac, so its
    # own logic is the thing that must not rot. Builds throwaway git repos; no
    # network, no build, no dependency on this checkout's state.
    add_test(NAME contributor-check
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_contributor_check.sh)
    set_tests_properties(contributor-check PROPERTIES TIMEOUT 120)
    # format_changed.sh is the only formatter invocation that does not rewrite
    # untouched lines (the tree does not round-trip under .clang-format), so
    # its hunk-to---lines plumbing is what must not rot. Drives a fake
    # clang-format in throwaway repos; no real formatter, no dependency on
    # this checkout's state.
    add_test(NAME format-changed-selftest
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_format_changed.sh)
    set_tests_properties(format-changed-selftest PROPERTIES TIMEOUT 120)
    # codex_review_signal.sh decides whether a pull request was reviewed at all,
    # and the two states it separates look identical from outside: a clean
    # review leaves only a reaction, and an unreachable API returns nothing.
    # Drives a stubbed `gh` in throwaway dirs; no network, no build.
    add_test(NAME codex-review-signal-selftest
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_codex_review_signal.sh)
    set_tests_properties(codex-review-signal-selftest PROPERTIES TIMEOUT 120)
    # worktree_lineage.sh is how every agent discovers whether a checkout is
    # safe to remove, so a wrong row is a deletion hazard. Builds a throwaway
    # repo and asserts each emitted column against the config it renders.
    add_test(NAME worktree-lineage-selftest
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_worktree_lineage.sh)
    set_tests_properties(worktree-lineage-selftest PROPERTIES TIMEOUT 120)
    # Builds throwaway CMake fixtures under both generators, so it is slower
    # than a text check and worth every second: the vacuous-test case is the
    # one that proves the harness reports a test that cannot fail rather than
    # blessing it. Graph parsing is unit-tested by
    # confirm-failure-driver-link-selftest, which keeps this one to the cases
    # that need a real generator.
    add_test(NAME confirm-failure-harness
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/test_confirm_failure.sh)
    set_tests_properties(confirm-failure-harness PROPERTIES TIMEOUT 300)
    add_test(NAME pulp-installer-mcp-contract
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_pulp_installer_mcp_contract.sh)
    # The suite drives the installer once per scenario, so its wall time tracks
    # how contended the host's executable-assessment service is rather than how
    # much work it does — a few seconds standalone, tens of seconds on a fully
    # loaded runner. The budget is ~5x the slowest run measured under saturation.
    # It cannot mask a hang: every subprocess the script spawns is a bounded
    # shell, awk, or sed invocation, with no network, sleep, or polling.
    set_tests_properties(pulp-installer-mcp-contract PROPERTIES TIMEOUT 120)
    add_test(NAME pulp-installer-checksums
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_installer_checksums.sh)
    set_tests_properties(pulp-installer-checksums PROPERTIES
        LABELS "tooling;installer" TIMEOUT 120)
    add_test(NAME pulp-installer-release-set
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_install_release_set.py)
    set_tests_properties(pulp-installer-release-set PROPERTIES
        LABELS "tooling;installer" TIMEOUT 120)
    add_test(NAME install-control-broker-activation
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_install_control_broker_activation.sh)
    set_tests_properties(install-control-broker-activation PROPERTIES
        LABELS "tooling;installer"
        TIMEOUT 30)
    # The installed layout, not the archive: after install.sh (including a
    # failed broker activation) every Mach-O binary's @rpath dependencies must
    # resolve. Compiles its own tiny dylib + binary; skips off macOS.
    if(Python3_Interpreter_FOUND)
        add_test(NAME install-rpath-closure
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_check_installed_rpaths.py)
        set_tests_properties(install-rpath-closure PROPERTIES
            LABELS "tooling;installer"
            TIMEOUT 120)
        # The README's verify-before-install recipe checks the website's
        # installer against tools/install/SHA256SUMS.
        add_test(NAME install-sha256sums-current
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_install_sha256sums.py)
        set_tests_properties(install-sha256sums-current PROPERTIES
            LABELS "tooling;installer"
            TIMEOUT 30)
    endif()
endif()
if(Python3_Interpreter_FOUND)
    # The AU component preflight the DAW bench runs before auval: bundle
    # metadata, signing, auval registration and the registrar diagnosis. A
    # failed log query or auval timeout must fail closed, not report a clean
    # registration. Every host tool is stubbed, so it runs on every host.
    add_test(NAME au-component-preflight-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_check_au_component_preflight.py")
    set_tests_properties(au-component-preflight-selftest PROPERTIES
        LABELS "tooling"
        TIMEOUT 60)
endif()
if(Python3_Interpreter_FOUND)
    # The frozen C0 ABI receipt was captured on darwin-arm64. Register its
    # governed nested build on the matching platform; the portable verifier
    # selftests remain part of every Python-enabled test manifest.
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        add_test(NAME sample-region-compat-baseline
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/sample_region_compat_baseline.py"
                --repo "${CMAKE_SOURCE_DIR}"
                --build-dir "${CMAKE_BINARY_DIR}/sample-region-compat-baseline-build"
                --negative-controls)
        # The longest test in the suite (70-270s on the gate). With no COST it
        # starts minutes in and finishes last; highest cost starts it first.
        set_tests_properties(sample-region-compat-baseline PROPERTIES
            LABELS "compatibility;sample-region"
            COST 150
            TIMEOUT 3600)
    endif()
    add_test(NAME sample-region-compat-baseline-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_SOURCE_DIR}/tools/scripts/test_sample_region_compat_baseline.py")
    set_tests_properties(sample-region-compat-baseline-selftest PROPERTIES
        LABELS "compatibility;sample-region"
        TIMEOUT 120)

    # tools/mcp is added after test/, so TARGET is necessarily false here even
    # in the normal build. Mirror its platform/top-level admission instead.
    if(NOT ANDROID AND NOT IOS AND PROJECT_IS_TOP_LEVEL)
        add_test(NAME pulp-mcp-binary-smoke
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_pulp_mcp_binary_smoke.py
                    $<TARGET_FILE:pulp-mcp>)
        set_tests_properties(pulp-mcp-binary-smoke PROPERTIES TIMEOUT 90)
        # GPU-off configurations omit pulp-cli, which provides the pulp-cpp test binary.
        if(UNIX AND PULP_ENABLE_GPU)
            add_test(NAME pulp-audio-discovery
                COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/test_audio_discovery.py
                        $<TARGET_FILE:pulp-cli> $<TARGET_FILE:pulp-mcp>)
        endif()
    endif()
    # Visual-fidelity diff harness unit + integration tests (PIL-based). The
    # tool (tools/import-design/fidelity_diff.py) measures how close an
    # imported + rendered design is to its captured Figma references. The
    # suite skips itself (exit 77) when Pillow is not installed, so it stays
    # green on PIL-less interpreters. Tagged `slow`: the integration
    # tests do pixel-scan image IO over the checked-in fixtures.
    add_test(NAME import-fidelity-diff
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_import_fidelity_diff.py)
    # 72-93 s on a GitHub-hosted Linux runner, so the 120 s cap timed out
    # about one main push run in three; 240 s keeps it a hang guard.
    set_tests_properties(import-fidelity-diff PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "import;fidelity;slow"
        TIMEOUT 240)

    # Pure comparison-protocol tests for the Chromium-oracle differential lab.
    # Corpus execution is intentionally not a unit test: it launches the
    # importer and a browser, while this test keeps schemas, matching, scoring,
    # promotion policy, and visual artifacts deterministic and fast.
    add_test(NAME importer-differential-lab
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_importer_differential_lab.py)
    set_tests_properties(importer-differential-lab PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "import;fidelity"
        TIMEOUT 30)

    # An undefined module-level read raises only when its line runs, so a
    # refactor can leave one on a path no test reaches. Scans the import
    # validation tools with the stdlib symtable (no pyflakes dependency).
    add_test(NAME import-validation-undefined-names
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_SOURCE_DIR}/tools/scripts/test_undefined_names_check.py)
    set_tests_properties(import-validation-undefined-names PROPERTIES
        LABELS "import"
        TIMEOUT 60)

    # Golden re-import regression tool (tools/import-validation/golden_regression.py)
    # — self-test for its structural edge map. Guards the uint8-wraparound fix
    # (a 255->0 dark-on-light edge must not vanish). Exits 77 (skips) when numpy
    # is unavailable.
    add_test(NAME golden-regression-selftest
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/../tools/import-validation/golden_regression.py
                --selftest)
    set_tests_properties(golden-regression-selftest PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "import;fidelity"
        TIMEOUT 30)

    # Labeled comparison-montage helper (tools/import-design/montage.py).
    # Builds titled reference-vs-render(s) montages (labels ON by default).
    # PIL-based; exits 77 (skips) on a PIL-less interpreter.
    add_test(NAME import-montage
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_import_montage.py)
    set_tests_properties(import-montage PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "import;fidelity"
        TIMEOUT 60)

    # Geometry-parity tool (tools/import-design/layout_parity.py): diffs a
    # design's own solved rects against Pulp's laid-out view tree, by node id.
    # Covers the parent-relative attribution + per-parent clustering that turn a
    # dropped alignment into ONE finding naming the parent instead of a wall of
    # near-identical lines. Pure stdlib — no PIL, no numpy, so it never skips.
    add_test(NAME import-layout-parity
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_layout_parity.py)
    set_tests_properties(import-layout-parity PROPERTIES
        LABELS "import;fidelity"
        TIMEOUT 60)

    # End-to-end layout-parity gate: .fig → import → render → dump → parity.
    # Proves pulp-import-design reproduces the layout the design specifies, node
    # for node, against Figma's own solved rects — no pixels, no thresholds.
    #
    # Gated on PULP_HAS_SKIA because --dump-layout implies --validate, which
    # RENDERS, and layout depends on text measurement: without Skia, text is
    # measured by character-width estimation, so the geometry is a different
    # quantity and parity against it would be noise. A skip that names the
    # dependency beats a gate that silently compares the wrong thing.
    # PROJECT_IS_TOP_LEVEL, not `if(TARGET pulp-import-design)`: test/ is added
    # before tools/import-design/, so the target does not exist yet at this
    # point and a TARGET check silently registers nothing. It is the same
    # condition the root CMakeLists uses to add the tool at all, and
    # $<TARGET_FILE:> below resolves at generate time, by which point it exists.
    pulp_test_retired_in_vellum_mode(import-layout-parity-gate _pulp_retired)
    if(PULP_HAS_SKIA AND PROJECT_IS_TOP_LEVEL AND NOT _pulp_retired)
        add_test(NAME import-layout-parity-gate
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/test_layout_parity_gate.py
                    --tool $<TARGET_FILE:pulp-import-design>
                    --fig ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/imports/fig/synthetic.fig
                    --decode ${CMAKE_SOURCE_DIR}/tools/import-design/fig_decode.mjs
                    --parity ${CMAKE_SOURCE_DIR}/tools/import-design/layout_parity.py)
        set_tests_properties(import-layout-parity-gate PROPERTIES
            SKIP_RETURN_CODE 77
            LABELS "import;fidelity;fig"
            TIMEOUT 180)
    endif()

    # Headless Figma REST exporter — font-capture + content-hash unit test.
    add_test(NAME figma-rest-export
        COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_figma_rest_export.py)
    set_tests_properties(figma-rest-export PROPERTIES
        LABELS "import" TIMEOUT 30)
endif()

# Setup-hook unit test — verifies hooks/scripts/check-pulp-cli.sh
# handles the three "is pulp available" states (on PATH / source-tree
# build / nothing) plus three invariants (always exits 0, banner goes
# to stderr, stale non-executable build/pulp doesn't false-positive).
# Hermetic (stages a tempdir layout per case), no real binary required.
if(UNIX)
    add_test(NAME check-pulp-cli-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_check_pulp_cli_hook.sh)
    set_tests_properties(check-pulp-cli-hook PROPERTIES TIMEOUT 15)
    # pulp-cli-autoupdate.sh — the SessionStart CLI auto-update. Hermetic
    # (stub curl and installer in a throwaway HOME); includes the case that
    # proves the session never waits on the network.
    add_test(NAME pulp-cli-autoupdate-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_pulp_cli_autoupdate.sh)
    set_tests_properties(pulp-cli-autoupdate-hook PROPERTIES TIMEOUT 60)

    # inject-claude-prefs.sh — the SessionStart hook that reads
    # claude.send_user_file from ~/.pulp/config.toml and injects the
    # SendUserFile preference. Hermetic: each case points PULP_CONFIG_FILE
    # at a staged config. Like the cli hook it must always exit 0.
    add_test(NAME inject-claude-prefs-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_inject_claude_prefs_hook.sh)
    set_tests_properties(inject-claude-prefs-hook PROPERTIES TIMEOUT 15)

    # Branch-independent continuity warning for old/superseded worktrees.
    add_test(NAME inject-worktree-lineage-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_inject_worktree_lineage_hook.sh)
    set_tests_properties(inject-worktree-lineage-hook PROPERTIES TIMEOUT 15)

    # claude_md_sync.py — injects origin/main's CLAUDE.md/AGENTS.md when a
    # checkout on an old branch would otherwise serve stale instructions.
    # Hermetic temp repos; also proves the user-level launcher refuses to run
    # a non-Pulp repository's script and that git status/index are untouched.
    add_test(NAME claude-md-sync-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_claude_md_sync_hook.sh)
    set_tests_properties(claude-md-sync-hook PROPERTIES TIMEOUT 60)

    # tool-registry-reminder.sh — the PostToolUse hook that catches an agent
    # hand-rolling a tool the registry already lists. Hermetic (synthetic tool
    # payloads). Asserts it fires on the real incident's signature and, just as
    # importantly, stays silent inside the registered tools themselves — a noisy
    # hook gets ignored, and an ignored hook is worse than none.
    add_test(NAME tool-registry-reminder-hook
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_tool_registry_reminder_hook.sh)
    set_tests_properties(tool-registry-reminder-hook PROPERTIES TIMEOUT 15)

    # Coverage widens every declared test TIMEOUT (a coverage tree runs the
    # same work at -O0 with instrumentation). Two halves, deliberately split:
    # the arithmetic is provable in cmake script mode without configuring
    # Pulp, while "a wedged process is still killed" needs a real CTest run
    # and is the control that keeps the widening honest.
    add_test(NAME pulp-test-timeout-scaling
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_SOURCE_DIR}/tools/cmake/test_pulp_test_timeout.cmake)
    set_tests_properties(pulp-test-timeout-scaling PROPERTIES TIMEOUT 60)

    # Direction check for the AddressSanitizer detector that relaxes the widget
    # bridge depth-cap assertions.
    add_executable(pulp-test-address-sanitizer-build-guard
        test_address_sanitizer_build_guard.cpp)
    target_link_libraries(pulp-test-address-sanitizer-build-guard PRIVATE
        Catch2::Catch2WithMain)
    target_include_directories(pulp-test-address-sanitizer-build-guard PRIVATE
        ${CMAKE_SOURCE_DIR}/test)
    if(PULP_SANITIZER STREQUAL "address")
        target_compile_definitions(pulp-test-address-sanitizer-build-guard PRIVATE
            PULP_TEST_EXPECT_ASAN=1)
    endif()
    if(NOT MSVC)
        target_compile_definitions(pulp-test-address-sanitizer-build-guard PRIVATE
            "$<$<CONFIG:Debug>:PULP_TEST_EXPECT_UNOPTIMISED=1>"
            "$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:PULP_TEST_EXPECT_UNOPTIMISED=0>")
    endif()
    catch_discover_tests(pulp-test-address-sanitizer-build-guard)
    add_test(NAME pulp-header-weight-sanitizer-gating
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_SOURCE_DIR}/tools/cmake/test_pulp_header_weight.cmake)
    set_tests_properties(pulp-header-weight-sanitizer-gating PROPERTIES TIMEOUT 120)
    # Coverage flags are driver-specific: clang-cl rejects -g1, so the
    # Windows coverage leg broke on every -Werror dependency.
    add_test(NAME pulp-coverage-instrumentation-flags
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_SOURCE_DIR}/tools/cmake/test_pulp_instrumentation_flags.cmake)
    set_tests_properties(pulp-coverage-instrumentation-flags PROPERTIES TIMEOUT 60)
    # WindowsApp also imports the OS icu.dll; as a link input it collides with
    # Skia's bundled ICU under lld-link, so it must stay a default library.
    add_test(NAME pulp-midi-windows-link-libs
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_SOURCE_DIR}/tools/cmake/test_midi_windows_link_libs.cmake)
    set_tests_properties(pulp-midi-windows-link-libs PROPERTIES TIMEOUT 60)
    # Fail at CONFIGURE if the script is not where the registration says.
    # A wrong path here does not fail configure on its own -- it produces
    # `***Failed 0.00 sec  No such file or directory` at run time, which reads
    # like the test executed and disagreed rather than never having run. Note
    # that this file is include()d from test/CMakeLists.txt, so
    # CMAKE_CURRENT_SOURCE_DIR is `test/`, NOT `test/cmake/`.
    set(_wedged_script "${CMAKE_CURRENT_SOURCE_DIR}/test_ctest_timeout_kills_wedged.sh")
    if(NOT EXISTS "${_wedged_script}")
        message(FATAL_ERROR
            "pulp-test-timeout-enforced points at a missing script: ${_wedged_script}")
    endif()
    add_test(NAME pulp-test-timeout-enforced
        COMMAND bash "${_wedged_script}")
    # Deliberately sleeps to the scaled budget; the wall time IS the assertion.
    set_tests_properties(pulp-test-timeout-enforced PROPERTIES TIMEOUT 120)

    # governed-build.sh — the shipyard local-backend build wrapper. Hermetic
    # (stub tartci): asserts bounded parallelism with no tartci, lease
    # acquire+release when granted, a non-failing leaseless fallback when the
    # lease is denied, and that a held lease keeps beating for the life of the
    # build without leaking the refresher.
    #
    # The heartbeat cases sleep on purpose — one runs at the default 60s
    # interval to prove teardown does not block on it — so the budget is
    # wall-clock, not CPU. It is not a candidate for tightening.
    add_test(NAME governed-build-wrapper
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_governed_build.sh)
    set_tests_properties(governed-build-wrapper PROPERTIES TIMEOUT 120)
endif()

# install.sh contract: install CLI + matching SDK in one
# shot, and the closing message must document upgrade/pinning. Without
# this, fresh-install users silently end up with a current CLI on top of
# whatever ancient SDK was previously cached at ~/.pulp/sdk/.
if(UNIX)
    add_test(NAME install-sh-runs-sdk-install
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_install_sh_runs_sdk_install.sh)
    set_tests_properties(install-sh-runs-sdk-install
        PROPERTIES TIMEOUT 10
        LABELS "tooling")

    # install.sh OS/arch → release-platform mapping, including Intel Mac
    # (darwin-x64). Guards the reverse-Rosetta regression where an x86_64
    # Mac was mapped to the arm64 tarball. Drives the real installer with
    # a mocked `uname` and PULP_PRINT_PLATFORM=1 (no network).
    add_test(NAME install-sh-platform-detect
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_install_platform_detect.sh)
    set_tests_properties(install-sh-platform-detect
        PROPERTIES TIMEOUT 30
        LABELS "tooling")

    # tools/install-shipyard.sh repairs a truncated Shipyard queue.json before
    # delegating to the pinned tag's upstream install.sh, and leaves a healthy
    # one alone. Offline: a stub `curl` serves a stand-in installer and the
    # binaries the real one would reuse are pre-placed in a temporary HOME.
    if(Python3_Interpreter_FOUND)
        add_test(NAME install-shipyard-queue-repair
            COMMAND ${Python3_EXECUTABLE}
                "${CMAKE_SOURCE_DIR}/tools/scripts/test_install_shipyard_queue_repair.py")
        set_tests_properties(install-shipyard-queue-repair
            PROPERTIES TIMEOUT 60
            LABELS "tooling")
    endif()
endif()

# Window-only capture invariants: spectr-roundtrip.sh must not
# silently fall back to full-screen
# screencapture, because terminal / desktop background then poisons
# the histogram diff against the REFERENCE render. Static-content
# regression pins the structural fix.
if(UNIX)
    add_test(NAME spectr-roundtrip-window-only-capture
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_spectr_roundtrip_window_only_capture.sh)
    set_tests_properties(spectr-roundtrip-window-only-capture
        PROPERTIES TIMEOUT 10
        LABELS "parser-import")
endif()

# Workspace freshness guard — refuse to run
# validation harnesses on a checkout behind origin/main. Test
# exercises 7 scenarios across enforce/warn/max-behind/bypass/json
# modes against synthetic git repos.
if(UNIX)
    add_test(NAME workspace-freshness
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_workspace_freshness.sh)
    set_tests_properties(workspace-freshness
        PROPERTIES TIMEOUT 30
        LABELS "tooling")
endif()

# Debug-SDK perf-killer guard smoke. Hermetic: runs the guard against a
# tempdir-fabricated SDK install,
# exercises the three branches (Debug-no-override → FATAL_ERROR,
# Debug-with-override → WARNING+proceed, Release → silent). Runs under
# `cmake -P` so it works on every platform without building the Pulp
# tree.
foreach(_pulp_debug_sdk_scenario
        "debug-no-override:fail"
        "debug-with-override:warn"
        "debug-lowercase:fail"
        "debug-mixed-case:fail"
        "release:silent")
    string(REPLACE ":" ";" _scenario_pair "${_pulp_debug_sdk_scenario}")
    list(GET _scenario_pair 0 _scenario_name)
    list(GET _scenario_pair 1 _scenario_outcome)
    add_test(NAME cmake-debug-sdk-guard-${_scenario_name}
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SRC_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/debug-sdk-guard-${_scenario_name}
            -DSCENARIO=${_scenario_name}
            -DEXPECTED_OUTCOME=${_scenario_outcome}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_debug_sdk_guard.cmake)
    set_tests_properties(cmake-debug-sdk-guard-${_scenario_name}
        PROPERTIES TIMEOUT 30)
endforeach()
unset(_pulp_debug_sdk_scenario)
unset(_scenario_pair)
unset(_scenario_name)
unset(_scenario_outcome)

# Android end-to-end smoke. Runs the tools/scripts/android_smoke.sh
# against a locally attached emulator or device. Skipped by default because
# the smoke requires an already-booted AVD/device and an arm64-v8a APK —
# set `PULP_ANDROID_SMOKE_ENABLED=1` in the environment to opt in. The
# script returns 77 when the env var is unset (ctest SKIP_RETURN_CODE).
# See docs/guides/platforms/android.md for the prereq list.
if(UNIX)
    add_test(NAME android-smoke
        COMMAND bash ${CMAKE_SOURCE_DIR}/tools/scripts/android_smoke.sh
                --skip-build --allow-no-gpu)
    set_tests_properties(android-smoke PROPERTIES
        ENVIRONMENT "PULP_ANDROID_SMOKE_FORCE_CTEST_SKIP=1"
        SKIP_RETURN_CODE 77
        TIMEOUT 600
        LABELS "android;smoke;manual")
endif()

# Example designated-initializer guard. Proves the example build rejects an
# out-of-declaration-order `.field` init — a hard GCC error that Clang only
# warns on, so it once passed the macOS gate and broke the release's Linux legs
# (the required PR gate builds PULP_BUILD_EXAMPLES=OFF; only release-cli compiles
# the examples). examples/CMakeLists.txt promotes it to an error under Clang;
# this asserts the guard is load-bearing on whatever compiler is present.
add_test(NAME cmake-examples-reorder-init-guard
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_examples_reorder_init_guard.sh)
set_tests_properties(cmake-examples-reorder-init-guard PROPERTIES
    SKIP_RETURN_CODE 77
    LABELS "cmake;examples"
    TIMEOUT 60)

# Inbound link-floor check. The gate itself (tools/cmake/PulpLinkFloor.cmake)
# runs at configure time over CMake's resolved link graph, so a configure that
# reached this point is already its verdict — and a verdict is worth nothing
# without evidence the checker can still say no. The selftest configures fixture
# projects with known graphs and asserts both the verdict and the reason given;
# --mutate then weakens the checker itself eleven ways and requires each
# weakening to be caught, so a green run cannot be the walk failing to arrive.
#
# What this selftest does NOT cover is the configuration axis: it configures its
# own fixture projects, so it stays green on a desktop tree while the real gate
# is failing under a narrower configure (iOS, or PULP_ENABLE_GPU=OFF) that
# reaches fewer modules than a debt list was recorded against. Reading a green
# selftest as "the link floor is healthy everywhere" is the mistake it invites.
#
# Note what the configure-time verdict does and does not cover: the assertion on
# a plugin lives in that plugin's CMakeLists, so it is evaluated only where
# examples are configured — the Shipyard mac/windows lanes
# (PULP_BUILD_EXAMPLES=ON) and ordinary dev builds, not the GitHub-hosted legs
# of build.yml, which configure with PULP_BUILD_EXAMPLES=OFF. The selftest below
# runs everywhere.
if(Python3_Interpreter_FOUND)
    add_test(NAME cmake-link-floor-selftest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tools/scripts/link_floor_selftest.py --mutate)
    set_tests_properties(cmake-link-floor-selftest PROPERTIES
        LABELS "cmake;gate"
        TIMEOUT 600)
endif()

add_test(NAME cmake-inspector-shipping-scanner
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/inspector-shipping-scanner
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_inspector_shipping_scanner.cmake)
set_tests_properties(cmake-inspector-shipping-scanner PROPERTIES
    LABELS "cmake;inspect;ship" TIMEOUT 30)

add_test(NAME cmake-pulp-add-plugin-unknown-args
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/pulp-add-plugin-unknown-args
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_add_plugin_unknown_args.cmake)
set_tests_properties(cmake-pulp-add-plugin-unknown-args PROPERTIES
    LABELS "cmake;format" TIMEOUT 120)

add_test(NAME cmake-pulp-add-plugin-editor-stack
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/pulp-add-plugin-editor-stack
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_add_plugin_editor_stack.cmake)
set_tests_properties(cmake-pulp-add-plugin-editor-stack PROPERTIES
    LABELS "cmake;format" TIMEOUT 120)

add_test(NAME cmake-pulp-vellum-editor-package
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/pulp-vellum-editor-package
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_vellum_editor_package.cmake)
set_tests_properties(cmake-pulp-vellum-editor-package PROPERTIES
    LABELS "cmake;format;vellum" TIMEOUT 120)

add_test(NAME cmake-control-shipping-matrix
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/control-shipping-matrix
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_shipping_matrix.cmake)
set_tests_properties(cmake-control-shipping-matrix PROPERTIES
    LABELS "cmake;control;ship;matrix" TIMEOUT 180)

add_test(NAME cmake-control-capability-markers
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_capability_markers.cmake)
set_tests_properties(cmake-control-capability-markers PROPERTIES
    LABELS "cmake;control;ship" TIMEOUT 60)

add_test(NAME cmake-installed-host-header-closure
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_installed_host_header_closure.cmake)
set_tests_properties(cmake-installed-host-header-closure PROPERTIES
    LABELS "cmake;control;inspect" TIMEOUT 60)

add_test(NAME cmake-control-capability-markers-nested
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/control-capability-markers-nested
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_capability_markers_nested.cmake)
set_tests_properties(cmake-control-capability-markers-nested PROPERTIES
    LABELS "cmake;control;ship" TIMEOUT 60)

# Every file under share/pulp is installed into each consumer's SDK, so none may
# name a build host, a local path, a user or a private repository. This scans
# the source copies of the Pulp-authored files installed there; vendored and
# build-generated files (three.js, runtime pins, the capability handoff) are
# covered by the same scan of the installed tree in cmake-pulp-install-layout.
# The contracts the install rules name, not every file in docs/contracts.
file(STRINGS "${CMAKE_SOURCE_DIR}/tools/cmake/PulpInstallRules.cmake" _pulp_installed_contract_lines
    REGEX "docs/contracts/[A-Za-z0-9_.-]+[.]json")
set(_pulp_share_contract_sources "")
foreach(_line IN LISTS _pulp_installed_contract_lines)
    string(REGEX MATCH "docs/contracts/[A-Za-z0-9_.-]+[.]json" _contract "${_line}")
    list(APPEND _pulp_share_contract_sources "${CMAKE_SOURCE_DIR}/${_contract}")
endforeach()
list(REMOVE_DUPLICATES _pulp_share_contract_sources)
file(GLOB _pulp_share_example_sources "${CMAKE_SOURCE_DIR}/examples/sample-region-allpass/*")
set(_pulp_share_sources
    ${_pulp_share_contract_sources}
    ${_pulp_share_example_sources}
    "${CMAKE_SOURCE_DIR}/docs/guides/gpu-validation-checklist.md"
    "${CMAKE_SOURCE_DIR}/docs/reference/cli.md"
    "${CMAKE_SOURCE_DIR}/docs/status/agent-capabilities.json"
    "${CMAKE_SOURCE_DIR}/docs/status/agent-capabilities.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/agent-capability-handoff.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/authority-navigation.json"
    "${CMAKE_SOURCE_DIR}/docs/status/authority-navigation.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/dsp-capabilities.json"
    "${CMAKE_SOURCE_DIR}/docs/status/dsp-capabilities.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/forge-catalog.json"
    "${CMAKE_SOURCE_DIR}/docs/status/forge-catalog.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.schema.json"
    "${CMAKE_SOURCE_DIR}/docs/status/gpu-recipes.yaml"
    "${CMAKE_SOURCE_DIR}/examples/capability-control/README.md"
    "${CMAKE_SOURCE_DIR}/examples/capability-control/control-examples.json"
    "${CMAKE_SOURCE_DIR}/examples/capability-control/generated/cli-walkthrough.sh"
    "${CMAKE_SOURCE_DIR}/examples/capability-control/generated/mcp-tools.jsonl"
    "${CMAKE_SOURCE_DIR}/ship/templates/entitlements.plist"
    "${CMAKE_SOURCE_DIR}/tools/cmake/threejs-runtime-manifest.json"
    "${CMAKE_SOURCE_DIR}/tools/scripts/ensure_signing_ready.sh"
    "${CMAKE_SOURCE_DIR}/tools/scripts/gpu_health_contract.py"
    "${CMAKE_SOURCE_DIR}/tools/scripts/json_schema_lite.py"
    "${CMAKE_SOURCE_DIR}/tools/scripts/verify_gpu_health_run_attestation.py")
list(JOIN _pulp_share_sources "\n" _pulp_share_source_lines)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/pulp-share-sources.txt" "${_pulp_share_source_lines}\n")
add_test(NAME cmake-share-files-no-host-identifiers
    COMMAND ${CMAKE_COMMAND}
        "-DSCAN_LIST=${CMAKE_CURRENT_BINARY_DIR}/pulp-share-sources.txt"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_no_host_identifiers.cmake)
set_tests_properties(cmake-share-files-no-host-identifiers PROPERTIES
    LABELS "cmake;ship" TIMEOUT 60)
# The licence texts are generated from NOTICE.md and the dependency manifest, so
# they are scanned here as well as in the installed tree.
if(Python3_EXECUTABLE)
    add_test(NAME cmake-notices-no-host-identifiers
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DPYTHON=${Python3_EXECUTABLE}
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/notices-no-host-identifiers
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_notices_no_host_identifiers.cmake)
    set_tests_properties(cmake-notices-no-host-identifiers PROPERTIES
        LABELS "cmake;ship" TIMEOUT 60)
endif()

add_test(NAME cmake-control-shipping-fresh-stamp
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/control-shipping-fresh-stamp
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_shipping_fresh_stamp.cmake)
set_tests_properties(cmake-control-shipping-fresh-stamp PROPERTIES
    LABELS "cmake;control;ship" TIMEOUT 60)

if(APPLE)
    add_test(NAME cmake-control-shipping-paren-name
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/control-shipping-paren-name
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_control_shipping_paren_name.cmake)
    set_tests_properties(cmake-control-shipping-paren-name PROPERTIES
        LABELS "cmake;control;ship" TIMEOUT 60)
endif()

add_test(NAME cmake-pulp-add-sparkle
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/pulp-add-sparkle
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_add_sparkle.cmake)
set_tests_properties(cmake-pulp-add-sparkle PROPERTIES
    LABELS "cmake;ship" TIMEOUT 120
    SKIP_REGULAR_EXPRESSION "SKIP: pulp_add_sparkle is macOS-only")

add_test(NAME cmake-pulp-cargo-staticlib-locked
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/pulp-cargo-staticlib-locked
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_cargo_staticlib_locked.cmake)
set_tests_properties(cmake-pulp-cargo-staticlib-locked PROPERTIES
    LABELS "cmake;rust" TIMEOUT 120)

add_test(NAME cmake-build-defaults
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/build-defaults
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_build_defaults.cmake)
set_tests_properties(cmake-build-defaults PROPERTIES
    LABELS "cmake" TIMEOUT 120
    SKIP_REGULAR_EXPRESSION "SKIP: ninja is not on PATH")

# Every CTest manifest must parse, including the ones behind an off-by-default
# option. A manifest body guarded by a flag such as PULP_ENABLE_SCENE3D is
# never read by an ordinary configure, so a syntax error inside it survives a
# fully green CI run and only surfaces for whoever next enables the flag. The
# checker parses each manifest with CMake itself and runs in well under a
# second, so it stays on the ordinary PR lane.
add_test(NAME cmake-test-manifest-parse
    COMMAND ${CMAKE_COMMAND}
        -DPULP_MANIFEST_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cmake
        -DPULP_MANIFEST_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/test-manifest-parse
        -P ${CMAKE_SOURCE_DIR}/tools/cmake/CheckTestManifestParse.cmake)
set_tests_properties(cmake-test-manifest-parse PROPERTIES
    LABELS "cmake;gate" TIMEOUT 120)

# Negative control for the checker above: it must reject a truncated command,
# an orphaned endif(), an unclosed if(), and an empty manifest directory.
add_test(NAME cmake-test-manifest-parse-selftest
    COMMAND ${CMAKE_COMMAND}
        -DPULP_MANIFEST_GUARD=${CMAKE_SOURCE_DIR}/tools/cmake/CheckTestManifestParse.cmake
        -DPULP_MANIFEST_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/test-manifest-parse-selftest
        -P ${CMAKE_SOURCE_DIR}/tools/cmake/CheckTestManifestParseSelfTest.cmake)
set_tests_properties(cmake-test-manifest-parse-selftest PROPERTIES
    LABELS "cmake;gate" TIMEOUT 120)

# Validation contract tests — schema and reality snapshot
add_executable(pulp-test-validation-contract test_validation_contract.cpp)
target_link_libraries(pulp-test-validation-contract PRIVATE Catch2::Catch2WithMain)
pulp_test_data(pulp-test-validation-contract PATHS
    docs/contracts/phase1-reality-snapshot.yaml
    docs/contracts/validation-report-v1.schema.json)
catch_discover_tests(pulp-test-validation-contract)

# pulp-build-info.json / runtime-pins.json machinery that needs no built
# bundle: build-time commit resolution, overrides, embedding, refusal of
# malformed input, and the Skia/Dawn/min-OS pin parsers against independent
# records. The per-bundle proof lives with the PulpGain example.
add_test(NAME cmake-bundle-build-info-contract
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/bundle-build-info-contract
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_bundle_build_info_contract.cmake)
set_tests_properties(cmake-bundle-build-info-contract PROPERTIES
    LABELS "cmake;ship"
    TIMEOUT 60)

# Verify installed metadata follows the enabled runtime catalog, including
# producer failure and a CPU-only exporter negative control.
if(Python3_Interpreter_FOUND)
    add_test(NAME cmake-forge-catalog-install
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_forge_catalog_install.py"
            --source "${CMAKE_SOURCE_DIR}")
    set_tests_properties(cmake-forge-catalog-install PROPERTIES
        LABELS "cmake;host;sdk" TIMEOUT 180)
endif()

# The unified release-artifact scanner: forbidden-marker list self-test,
# negative control, and per-class scans. Lives beside the control-shipping
# scanner tests above because it is the same family of `cmake -P` artifact
# scans and the control scanner reads the same list.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/release_artifact_tests.cmake")

# The installed package config puts libfontconfig after Skia on Pulp::canvas.
add_test(NAME cmake-canvas-fontconfig-link
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/canvas-fontconfig-link
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_canvas_fontconfig_link.cmake)
set_tests_properties(cmake-canvas-fontconfig-link PROPERTIES
    LABELS "cmake;format" TIMEOUT 60)

# The installed package config serves Pulp's UI target names from Vellum in an
# SDK built without Pulp's own UI libraries, and defines nothing otherwise. The
# stand-in scenarios run everywhere. `real` and `wrong-version` need a Vellum
# SDK: in a build that found one (PULP_ENABLE_PULP_VELLUM=ON, as the Vellum SDK
# consumer lane configures) they carry the pulp-vellum label that lane runs and
# must not skip; elsewhere they report SKIP.
foreach(_vellum_ui_compat_scenario
        wiring shape pulp-ui partial-ui view-core missing twice no-bridge
        no-vellum real wrong-version view-native gpu-guard gpu-owner-real)
    set(_vellum_ui_compat_test "cmake-vellum-ui-compat-${_vellum_ui_compat_scenario}")
    set(_vellum_ui_compat_args "")
    set(_vellum_ui_compat_labels "cmake;sdk")
    if(_vellum_ui_compat_scenario STREQUAL "real" OR _vellum_ui_compat_scenario STREQUAL "wrong-version")
        if(Vellum_DIR)
            set(_vellum_ui_compat_args -DVELLUM_DIR=${Vellum_DIR} -DREQUIRE_VELLUM=ON)
            if(_vellum_ui_compat_scenario STREQUAL "real")
                list(APPEND _vellum_ui_compat_args -DCHOC_DIR=${choc_SOURCE_DIR})
            endif()
            set(_vellum_ui_compat_labels "cmake;sdk;pulp-vellum")
        endif()
    elseif(_vellum_ui_compat_scenario STREQUAL "gpu-owner-real")
        # Needs an installed gpu-runtime package beside the Vellum SDK; a build
        # that fetches gpu-runtime from source has none and reports SKIP.
        if(Vellum_DIR AND PULP_GPU_RUNTIME_PREFIX)
            set(_vellum_ui_compat_args -DVELLUM_DIR=${Vellum_DIR}
                -DGPU_RUNTIME_DIR=${PULP_GPU_RUNTIME_PREFIX}
                -DGPU_RUNTIME_SKIA_DIR=${SKIA_DIR})
        endif()
    endif()
    add_test(NAME ${_vellum_ui_compat_test}
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-compat
            -DSCENARIO=${_vellum_ui_compat_scenario}
            ${_vellum_ui_compat_args}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_compat_package.cmake)
    set_tests_properties(${_vellum_ui_compat_test} PROPERTIES
        LABELS "${_vellum_ui_compat_labels}"
        SKIP_REGULAR_EXPRESSION "SKIP: (no installed Vellum SDK|gpu-owner-real needs)")
endforeach()
unset(_vellum_ui_compat_scenario)
unset(_vellum_ui_compat_test)
unset(_vellum_ui_compat_args)
unset(_vellum_ui_compat_labels)

# PULP_UI_FROM_VELLUM_IN_TREE: the source tree with Pulp's UI directories left
# out and the UI names served from Vellum. `guards` uses stand-ins and runs
# everywhere. `real` configures this tree twice against the Vellum SDK the build
# found; registered with it, it carries the pulp-vellum label the Vellum SDK
# consumer lane runs and fails rather than skips.
add_test(NAME cmake-vellum-ui-in-tree-guards
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=guards
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-guards PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 120)
add_test(NAME cmake-vellum-ui-in-tree-graph-editor
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=graph-editor
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-graph-editor PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 120)
add_test(NAME cmake-vellum-ui-in-tree-sdk-provenance
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=sdk-provenance
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-sdk-provenance PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 60)
add_test(NAME cmake-vellum-ui-in-tree-install-rules
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=install-rules
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-install-rules PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 60)
add_test(NAME cmake-vellum-ui-in-tree-test-guards
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=test-guards
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-test-guards PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 60)
add_test(NAME cmake-vellum-ui-in-tree-retired-tests
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=retired-tests
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-retired-tests PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 120)
add_test(NAME cmake-vellum-ui-in-tree-cli-force-load
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=cli-force-load
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-cli-force-load PROPERTIES
    LABELS "cmake;sdk" TIMEOUT 120
    SKIP_REGULAR_EXPRESSION "SKIP: the CLI force-load is macOS only")
set(_vellum_ui_in_tree_args "")
set(_vellum_ui_in_tree_labels "cmake;sdk")
if(Vellum_DIR)
    set(_vellum_ui_in_tree_args -DVELLUM_DIR=${Vellum_DIR} -DREQUIRE_VELLUM=ON)
    set(_vellum_ui_in_tree_labels "cmake;sdk;pulp-vellum")
endif()
add_test(NAME cmake-vellum-ui-in-tree-real
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/vellum-ui-in-tree
        -DSCENARIO=real
        ${_vellum_ui_in_tree_args}
        "-DPULP_CONTROL_DAEMON_TEST=$<$<TARGET_EXISTS:pulp-test-control-broker-daemon>:$<TARGET_FILE:pulp-test-control-broker-daemon>>"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_vellum_ui_in_tree.cmake)
set_tests_properties(cmake-vellum-ui-in-tree-real PROPERTIES
    LABELS "${_vellum_ui_in_tree_labels}" TIMEOUT 120
    SKIP_REGULAR_EXPRESSION "SKIP: no installed Vellum SDK")
if(Vellum_DIR)
    # With a Vellum SDK it configures the tree with the option off and on,
    # builds format-core, format-view, pulp-vellum and a CLAP probe plug-in in
    # the in-tree mode and, once the GPU-on mode generates, the control broker,
    # its Standalone control host and a control-enabled probe plug-in, so it
    # runs in the Vellum SDK consumer lane (pulp-vellum) and not on the
    # required gate (slow). The whole scenario took about 26 minutes on a
    # loaded M5 with a warm compiler cache, so it gets 45.
    set_tests_properties(cmake-vellum-ui-in-tree-real PROPERTIES
        LABELS "cmake;sdk;pulp-vellum;slow" TIMEOUT 2700)
endif()
unset(_vellum_ui_in_tree_args)

# A tree with the UI from Vellum in tree adds only the examples the manifest
# classes audio-only; the skip list must equal the manifest's non-retained set
# (examples/vellum_mode.cmake, test/cmake/test_examples_vellum_mode.cmake).
add_test(NAME cmake-examples-vellum-mode-selection
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/examples-vellum-mode
        "-DGENERATOR=${CMAKE_GENERATOR}"
        "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_examples_vellum_mode.cmake)
set_tests_properties(cmake-examples-vellum-mode-selection PROPERTIES LABELS "cmake;examples")

# The private scratch directory those projects use: the temporary root choice
# for both platforms on any host, the source-tree check, private allocation and
# cleanup after a failure (test/cmake/test_scratch_temp_dir.cmake).
add_test(NAME cmake-scratch-temp-dir
    COMMAND ${CMAKE_COMMAND}
        -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/scratch-temp-dir
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_scratch_temp_dir.cmake)
set_tests_properties(cmake-scratch-temp-dir PROPERTIES LABELS "cmake" TIMEOUT 30)

# `pulp create --type app` and `--type bare` as standalone projects against the
# installed SDK, whichever UI it serves: they configure, build and, on macOS,
# run headless with a drawn capture
# (test/cmake/test_create_standalone_templates_sdk_consumer.cmake).
if(PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL AND NOT ANDROID AND NOT IOS)
    add_test(NAME cmake-create-standalone-templates-sdk-consumer
        COMMAND ${CMAKE_COMMAND}
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            "-DPULP_CLI=$<TARGET_FILE:pulp-cli>"
            "-DPULP_PARENT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_create_standalone_templates_sdk_consumer.cmake)
    set_tests_properties(cmake-create-standalone-templates-sdk-consumer PROPERTIES
        LABELS "cli;create-template;sdk;slow;gui" TIMEOUT 1800
        PULP_SELECT_WITH_TARGETS "pulp-cli"
        REQUIRED_FILES "$<TARGET_FILE:pulp-cli>")
endif()

# The `pulp create` templates whose program runs StandaloneApp (app, bare) or
# opens a Vellum view editor (--ui vellum), scaffolded by the built CLI,
# built, and run headless in the default SDK; a blank capture fails
# (test/cmake/test_create_templates_default.cmake). The --ui vellum editors
# are checked when Vellum_DIR names a Vellum SDK, which puts the test in the
# Vellum SDK consumer lane too.
if(APPLE AND PULP_ENABLE_GPU AND PROJECT_IS_TOP_LEVEL)
    set(_create_templates_default_args "")
    set(_create_templates_default_labels "cli;create-template;sdk;slow;gui")
    if(Vellum_DIR)
        set(_create_templates_default_args -DVELLUM_DIR=${Vellum_DIR})
        list(APPEND _create_templates_default_labels pulp-vellum)
    endif()
    # The scratch tree takes this build's UI mode, so a Vellum-mode build checks
    # the templates in that mode.
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        list(APPEND _create_templates_default_args -DUI_FROM_VELLUM=ON)
    else()
        list(APPEND _create_templates_default_args -DUI_FROM_VELLUM=OFF)
    endif()
    add_test(NAME cmake-create-templates-default
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/create-templates-default
            "-DPULP_CLI=$<TARGET_FILE:pulp-cli>"
            -DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}
            ${_create_templates_default_args}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_create_templates_default.cmake)
    set_tests_properties(cmake-create-templates-default PROPERTIES
        LABELS "${_create_templates_default_labels}" TIMEOUT 5400
        PULP_SELECT_WITH_TARGETS "pulp-cli"
        REQUIRED_FILES "$<TARGET_FILE:pulp-cli>"
        SKIP_REGULAR_EXPRESSION "SKIP: ")
    unset(_create_templates_default_args)
    unset(_create_templates_default_labels)
endif()
unset(_vellum_ui_in_tree_labels)

# The consumer modules read PULP_UI_PROVIDER, so a Vellum-backed Pulp::view
# never has Pulp's view, render or editor-adapter sources compiled against it.
foreach(_ui_provider_scenario provider editor no-editor aax bundle script reload objc bytecode standalone)
    add_test(NAME cmake-ui-provider-${_ui_provider_scenario}
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DFIXTURE_DIR=${CMAKE_CURRENT_BINARY_DIR}/ui-provider-consumer
            -DSCENARIO=${_ui_provider_scenario}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_ui_provider_consumer_modules.cmake)
    set_tests_properties(cmake-ui-provider-${_ui_provider_scenario} PROPERTIES
        LABELS "cmake;sdk"
        SKIP_REGULAR_EXPRESSION "SKIP: (thin reload logic is not supported on Windows|the view ObjC cluster is macOS-only|AAX builds only on macOS and Windows)")
endforeach()
unset(_ui_provider_scenario)

if(UNIX)
    if(Python3_Interpreter_FOUND)
        add_test(NAME pulp.plugin-identity-contract
            COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tools/cmake/test_pulp_plugin_identity.py")
        set_tests_properties(pulp.plugin-identity-contract PROPERTIES LABELS "pr")
    endif()
    add_test(NAME cmake-plugin-module-fontconfig
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-module-fontconfig
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_module_fontconfig.cmake)
    set_tests_properties(cmake-plugin-module-fontconfig PROPERTIES
        LABELS "cmake;format"
        TIMEOUT 120
        SKIP_REGULAR_EXPRESSION "SKIP: configure-and-build probe is Linux-only")

    add_test(NAME cmake-plugin-module-probe-exit-status
        COMMAND ${CMAKE_COMMAND}
            -DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/plugin-module-probe-exit-status
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_plugin_module_probe.cmake)
    set_tests_properties(cmake-plugin-module-probe-exit-status PROPERTIES
        LABELS "cmake;format" TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME sysex-dump-inspector-installed-sdk
        COMMAND "${CMAKE_COMMAND}"
            "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
            "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            -DPULP_EXAMPLE_NAME=sysex-dump-inspector
            -DPULP_EXPECTED_TESTS=1
            -DPULP_PARENT_BUILD_TYPE=$<CONFIG>
            "-DPULP_PARENT_GENERATOR=${CMAKE_GENERATOR}"
            -P "${CMAKE_CURRENT_LIST_DIR}/test_g11_recording_publication_consumer.cmake")
    set_tests_properties(sysex-dump-inspector-installed-sdk PROPERTIES
        LABELS "cmake;examples;installed-sdk;midi;slow"
        TIMEOUT 1800)
endif()

if(NOT CMAKE_CROSSCOMPILING)
    add_test(NAME midi-parameter-write-installed-sdk
        COMMAND "${CMAKE_COMMAND}"
            "-DPULP_BUILD_DIR=${CMAKE_BINARY_DIR}"
            "-DPULP_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            -DPULP_EXAMPLE_NAME=midi-parameter-write
            -DPULP_EXPECTED_TESTS=1
            -DPULP_PARENT_BUILD_TYPE=$<CONFIG>
            "-DPULP_PARENT_GENERATOR=${CMAKE_GENERATOR}"
            -P "${CMAKE_CURRENT_LIST_DIR}/test_g11_recording_publication_consumer.cmake")
    set_tests_properties(midi-parameter-write-installed-sdk PROPERTIES
        LABELS "cmake;examples;installed-sdk;midi;slow"
        TIMEOUT 1800)
endif()

add_test(NAME pulp-gpu-runtime-anchors
    COMMAND ${CMAKE_COMMAND} -P
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_pulp_gpu_runtime_anchors.cmake)
set_tests_properties(pulp-gpu-runtime-anchors PROPERTIES
    LABELS "cmake;gpu;provider"
    TIMEOUT 30)
