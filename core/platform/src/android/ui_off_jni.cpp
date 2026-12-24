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

#endif // __ANDROID__
