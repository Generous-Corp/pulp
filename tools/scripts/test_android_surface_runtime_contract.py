#!/usr/bin/env python3
"""Host-side contract checks for the private Android SurfaceRuntime seam.

These checks deliberately inspect the Android sources without pretending that a
host build proves an Android/NDK or emulator run.  They pin ownership and JNI
surface invariants that would otherwise only fail late in an APK build or
during surface recreation.
"""

from __future__ import annotations

import pathlib
import re
import unittest

import check_android_jni_exports


ROOT = pathlib.Path(__file__).resolve().parents[2]
# The test list selects this test on a change to the root file (script_test_inputs.py).
DECLARED_SCRIPT_INPUTS = ("CMakeLists.txt",)
ANDROID_RENDER = ROOT / "integrations" / "legacy-platform-hosts" / "android" / "src"
DEMO = (ANDROID_RENDER / "gpu_surface_android.cpp").read_text(encoding="utf-8")
RUNTIME = (ANDROID_RENDER / "surface_runtime_android.cpp").read_text(encoding="utf-8")
INTERNAL = (ANDROID_RENDER / "gpu_surface_android_internal.hpp").read_text(encoding="utf-8")
JNI = (ANDROID_RENDER / "gpu_surface_android_jni.cpp").read_text(encoding="utf-8")
KOTLIN = (
    ROOT / "android" / "app" / "src" / "main" / "kotlin" / "com" / "pulp"
    / "render" / "PulpSurfaceView.kt"
).read_text(encoding="utf-8")
ACTIVITY = (
    ROOT / "android" / "app" / "src" / "main" / "kotlin" / "com" / "pulp" / "PulpActivity.kt"
).read_text(encoding="utf-8")
CMAKE = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
ANDROID_OPTIONS = (ROOT / "tools" / "cmake" / "PulpAndroidOptions.cmake").read_text(encoding="utf-8")
VELLUM_ANDROID = (ROOT / "integrations" / "pulp-vellum-android" / "CMakeLists.txt").read_text(
    encoding="utf-8"
)
VELLUM_RESOLVE = (ROOT / "tools" / "cmake" / "PulpVellumResolve.cmake").read_text(encoding="utf-8")
VELLUM_SCREEN = (
    ROOT / "integrations" / "pulp-vellum-android" / "src" / "demo_synth_screen.cpp"
).read_text(encoding="utf-8")
SCRIPT = (ROOT / "android" / "app" / "src" / "main" / "assets" / "synth_ui.js").read_text(
    encoding="utf-8"
)
UI_OFF_JNI = (ROOT / "core" / "platform" / "src" / "android" / "ui_off_jni.cpp").read_text(
    encoding="utf-8"
)


class SurfaceRuntimeOwnershipContract(unittest.TestCase):
    def test_runtime_owns_native_gpu_lifecycle(self) -> None:
        for token in (
            "ANativeWindow_acquire",
            "ANativeWindow_release",
            "GpuSurface::create_dawn",
            "AChoreographer_getInstance",
            "active_frames_",
            "surface_destroyed",
        ):
            self.assertIn(token, RUNTIME)

        # The demo TU reaches the lifecycle only through the private owner.
        self.assertIn("static SurfaceRuntime g_surface_runtime{android_render_frame};", DEMO)
        self.assertIn("g_surface_runtime.surface_created(window, g_display_density);", DEMO)
        self.assertIn("// Keep the old first-frame behavior", DEMO)
        self.assertIn("android_render_frame();", DEMO)
        for forbidden in (
            "static std::unique_ptr<GpuSurface>",
            "static std::unique_ptr<SkiaSurface>",
            "static ANativeWindow* g_native_window",
            "static AChoreographer* g_choreographer",
            "static std::mutex g_surface_mutex",
        ):
            self.assertNotIn(forbidden, DEMO)

    def test_failure_and_destroy_release_in_order(self) -> None:
        self.assertIn("surface_valid_ = false", RUNTIME)
        self.assertIn("skia_surface_.reset();", RUNTIME)
        self.assertIn("gpu_surface_.reset();", RUNTIME)
        self.assertIn("frame_cv_.wait(lock, [this] { return active_frames_ == 0; });", RUNTIME)
        self.assertLess(RUNTIME.index("skia_surface_.reset();"), RUNTIME.index("gpu_surface_.reset();"))
        self.assertIn("ANativeWindow_release(native_window_)", RUNTIME)

    def test_frame_access_is_guarded(self) -> None:
        self.assertIn("bool SurfaceRuntime::begin_frame()", RUNTIME)
        self.assertIn("++active_frames_;", RUNTIME)
        self.assertIn("struct FrameGuard", DEMO)
        self.assertIn("runtime.end_frame();", DEMO)

    def test_demo_fallback_and_interaction_boundary_remains(self) -> None:
        for token in (
            "create_js_ui",
            "kSynthUiScript",
            "create_demo_view_hierarchy",
            "android_touch_down",
            "android_touch_cancel",
            "android_on_drop",
        ):
            self.assertIn(token, DEMO)
        self.assertIn("script.empty()", DEMO)

    def test_jni_names_remain_stable(self) -> None:
        names = (
            "nativeSetDisplayDensity",
            "nativeSetSafeAreaInsets",
            "nativeOnSurfaceCreated",
            "nativeOnSurfaceResized",
            "nativeOnSurfaceDestroyed",
            "nativeGetGpuAdapterInfo",
            "nativeOnTouchDown",
            "nativeOnTouchMove",
            "nativeOnTouchUp",
            "nativeOnTouchCancel",
            "nativeOnDrop",
        )
        for name in names:
            self.assertIn(f"Java_com_pulp_render_PulpSurfaceView_{name}", JNI)

    def test_surface_view_stays_on_the_main_thread(self) -> None:
        self.assertIn("integrations/legacy-platform-hosts/android/src/surface_runtime_android.cpp", CMAKE)
        # Vellum's window host draws on the thread that calls it, so the view may
        # neither start a thread nor put off the end of its surface.
        for forbidden in ("HandlerThread", "Handler(", "Thread(", ".post", "CountDownLatch"):
            self.assertNotIn(forbidden, KOTLIN)
        for callback, native in (
            ("surfaceCreated", "nativeOnSurfaceCreated(holder.surface)"),
            ("surfaceChanged", "nativeOnSurfaceResized(width, height)"),
            ("surfaceDestroyed", "nativeOnSurfaceDestroyed()"),
            ("onTouchEvent", "nativeOnTouchEvent(event)"),
        ):
            body = KOTLIN[KOTLIN.index(f"override fun {callback}(") :]
            self.assertIn(native, body[: body.index("\n    }\n")])

    def test_a_replaced_activity_leaves_the_synth_running(self) -> None:
        for start, end in (("onCreate", "onResume"), ("onResume", "onPause")):
            body = ACTIVITY.split(f"override fun {start}(")[1].split(f"override fun {end}(")[0]
            self.assertIn("newest = this", body)
        destroy = ACTIVITY[ACTIVITY.index("override fun onDestroy(") :]
        destroy = destroy[: destroy.index("\n    }\n")]
        self.assertLess(destroy.index("if (newest === this)"), destroy.index("nativeOnShutdown()"))

    def test_ui_off_keeps_audio_jni_free_of_pulp_ui(self) -> None:
        self.assertIn('option(PULP_ANDROID_UI "Build Pulp\'s legacy Android UI host" OFF)', ANDROID_OPTIONS)
        self.assertIn("PULP_ANDROID_UI_OFF", CMAKE)
        self.assertIn("core/platform/src/android/ui_off_jni.cpp", CMAKE)
        jni_block = CMAKE[CMAKE.index("target_link_libraries(pulp-jni PRIVATE") :]
        jni_block = jni_block[:jni_block.index(")", jni_block.index("target_link_libraries"))]
        for forbidden in ("pulp::canvas", "pulp::view", "pulp::render"):
            self.assertNotIn(forbidden, jni_block)
        for name in (
            "nativeOnSurfaceCreated",
            "nativeOnSurfaceDestroyed",
            "nativeOnTouchEvent",
            "nativeOnDrop",
        ):
            self.assertIn(f"Java_com_pulp_render_PulpSurfaceView_{name}", UI_OFF_JNI)

    def test_vellum_ui_is_opt_in_and_excludes_the_legacy_host(self) -> None:
        self.assertIn("option(PULP_ANDROID_VELLUM_UI", ANDROID_OPTIONS)
        self.assertIn("PULP_ANDROID_VELLUM_UI AND PULP_ANDROID_UI", ANDROID_OPTIONS)
        # Asking for the UI asks for the SDK, through the one resolver.
        self.assertIn("    PULP_ANDROID_VELLUM_UI\n", VELLUM_RESOLVE)
        self.assertIn(
            "    if(PULP_ANDROID_VELLUM_UI)\n"
            "        target_link_libraries(pulp-jni PRIVATE pulp-vellum-android)\n"
            "    endif()\n",
            CMAKE,
        )
        self.assertIn("find_package(Vellum CONFIG REQUIRED", VELLUM_ANDROID)
        self.assertIn("target_link_libraries(pulp-vellum-android INTERFACE", VELLUM_ANDROID)
        self.assertNotIn("pulp::", VELLUM_ANDROID)

    def test_vellum_screen_and_blank_surface_define_the_same_natives(self) -> None:
        declared = set(re.findall(r"private external fun (\w+)\(", KOTLIN))
        blank = UI_OFF_JNI[UI_OFF_JNI.index("#if !defined(PULP_ANDROID_VELLUM_UI)") :]
        blank = blank[: blank.index("#endif // !PULP_ANDROID_VELLUM_UI")]
        for source in (VELLUM_SCREEN, blank):
            defined = re.findall(r"\bJava_com_pulp_render_PulpSurfaceView_(\w+)\(", source)
            self.assertEqual(sorted(defined), sorted(declared))
        self.assertIn("/src/demo_synth_screen.cpp", VELLUM_ANDROID)
        self.assertIn("PULP_ANDROID_VELLUM_UI=1", VELLUM_ANDROID)

    def test_every_control_the_screen_reads_is_in_the_script(self) -> None:
        ids = re.findall(r'(?:knob|fader|toggle)\("([\w-]+)", p\.', VELLUM_SCREEN)
        self.assertEqual(len(ids), 20)
        for control in ids:
            group = control.rpartition("-")[0]
            self.assertIn(f'const id = "{group}-" + i;' if group else f'"{control}"', SCRIPT)

    def test_ui_off_defines_every_declared_native(self) -> None:
        # The APK export check runs only on push and nightly; this is the
        # pre-merge half: each native the app declares has a UI-off definition.
        declared = set()
        for path in (ROOT / "android" / "app" / "src" / "main").rglob("*"):
            if path.suffix in (".kt", ".java"):
                declared.update(check_android_jni_exports.declared_natives(path))
        defined = set()
        for source in (
            "core/platform/src/android/jni_bridge.cpp",
            "core/platform/src/android/ui_off_jni.cpp",
            "core/platform/src/android/file_provider.cpp",
            "core/platform/src/android/lifecycle.cpp",
            "core/platform/src/android/permissions.cpp",
            "core/platform/src/android/permissions_backend.cpp",
            "core/audio/platform/android/audio_jni.cpp",
            "core/audio/platform/android/tone_generator.cpp",
            "core/midi/platform/android/android_midi.cpp",
            "core/midi/platform/android/ble_midi_android.cpp",
        ):
            text = (ROOT / source).read_text(encoding="utf-8")
            defined.update(re.findall(r"\b(Java_com_\w+)\s*\(", text))
        self.assertTrue(declared)
        self.assertEqual(sorted(declared - defined), [])


if __name__ == "__main__":
    unittest.main()
