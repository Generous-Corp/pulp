#if defined(__ANDROID__)

#include <jni.h>

// The interim Android UI-off app keeps its audio/lifecycle Activity and uses a
// blank SurfaceView. These exports preserve that Kotlin ABI while the Vellum
// surface host is being ported. They deliberately do not include Pulp view,
// canvas or render headers.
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
extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnTouchDown(
    JNIEnv*, jobject, jint, jfloat, jfloat, jfloat) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnTouchMove(
    JNIEnv*, jobject, jint, jfloat, jfloat, jfloat) {}
extern "C" JNIEXPORT void JNICALL Java_com_pulp_render_PulpSurfaceView_nativeOnTouchUp(JNIEnv*,
                                                                                       jobject,
                                                                                       jint, jfloat,
                                                                                       jfloat) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnTouchCancel(JNIEnv*, jobject, jint, jfloat, jfloat) {}
extern "C" JNIEXPORT void JNICALL
Java_com_pulp_render_PulpSurfaceView_nativeOnDrop(JNIEnv*, jobject, jobjectArray, jfloat, jfloat) {}

#endif // __ANDROID__
