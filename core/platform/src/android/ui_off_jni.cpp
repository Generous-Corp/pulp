#if defined(__ANDROID__)

#include <jni.h>

#if !defined(PULP_ANDROID_VELLUM_UI)
// The app without a screen keeps its audio/lifecycle Activity and a blank
// SurfaceView, whose Kotlin class still needs its natives. With
// PULP_ANDROID_VELLUM_UI, integrations/pulp-vellum-android defines them.
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeSetDisplayDensity(JNIEnv*, jobject, jfloat) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeSetSafeAreaInsets(
    JNIEnv*, jobject, jfloat, jfloat, jfloat, jfloat) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceCreated(JNIEnv*, jobject, jobject) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceResized(JNIEnv*, jobject, jint, jint) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnSurfaceDestroyed(JNIEnv*, jobject) {}
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeGetGpuAdapterInfo(JNIEnv*, jobject) {
    return nullptr;
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnTouchEvent(JNIEnv*, jobject, jobject) {
    return JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnDrop(JNIEnv*, jobject, jobjectArray, jfloat, jfloat) {}
#endif // !PULP_ANDROID_VELLUM_UI

// The accessibility delegate stays installed on the blank surface, so TalkBack
// calls these: report no nodes.
extern "C" JNIEXPORT jint JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetAccessibilityNodeCount(JNIEnv*,
                                                                                      jobject) {
    return 0;
}
extern "C" JNIEXPORT jint JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRole(JNIEnv*, jobject, jint) {
    return 0;
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeLabel(JNIEnv* env, jobject,
                                                                         jint) {
    return env->NewStringUTF("");
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeValue(JNIEnv* env, jobject,
                                                                         jint) {
    return env->NewStringUTF("");
}
extern "C" JNIEXPORT jfloat JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRangeMin(JNIEnv*, jobject,
                                                                            jint) {
    return 0.0f;
}
extern "C" JNIEXPORT jfloat JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRangeMax(JNIEnv*, jobject,
                                                                            jint) {
    return 0.0f;
}
extern "C" JNIEXPORT jint JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeRowCount(JNIEnv*, jobject,
                                                                            jint) {
    return 0;
}
extern "C" JNIEXPORT jint JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativeGetNodeColumnCount(JNIEnv*, jobject,
                                                                               jint) {
    return 0;
}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_accessibility_PulpAccessibilityDelegate_nativePerformAction(JNIEnv*, jobject, jint,
                                                                          jint, jfloat) {}

// Motion tracing is off without the view runtime that samples it.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_pulp_motion_PulpMotionNative_nativeTracingEnabled(JNIEnv*, jobject) {
    return JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_motion_PulpMotionNative_nativePublishValue(
    JNIEnv*, jobject, jstring, jstring, jdouble, jdouble, jint) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_motion_PulpMotionNative_nativePublishComponents(
    JNIEnv*, jobject, jstring, jstring, jobjectArray, jdoubleArray, jdouble, jint) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_motion_PulpMotionNative_nativeSetAmbientProvenance(
    JNIEnv*, jobject, jstring, jstring, jstring, jint) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_motion_PulpMotionNative_nativeClearAmbientProvenance(JNIEnv*, jobject) {}
extern "C" JNIEXPORT jint JNICALL
Java_com_pulp_motion_PulpMotionNative_nativeRegisterGeometryTrace(JNIEnv*, jobject, jstring, jint) {
    return 0;
}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_motion_PulpMotionNative_nativeUpdateGeometry(
    JNIEnv*, jobject, jint, jstring, jdouble, jdouble, jdouble, jdouble) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_motion_PulpMotionNative_nativeDetachTrace(JNIEnv*,
                                                                                          jobject,
                                                                                          jint) {}

#endif // __ANDROID__
