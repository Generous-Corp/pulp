# Android build options shared by the Gradle app and the native target.
# Android defaults to the audio/DSP host while its Vellum UI host is in flight.
if(ANDROID)
    option(PULP_ANDROID_UI "Build Pulp's legacy Android UI host" OFF)
else()
    set(PULP_ANDROID_UI ON CACHE BOOL "Build Pulp's legacy Android UI host")
endif()

set(PULP_ANDROID_UI_OFF FALSE)
if(ANDROID AND NOT PULP_ANDROID_UI)
    set(PULP_ANDROID_UI_OFF TRUE)
    add_compile_definitions(PULP_ANDROID_UI_OFF=1)
endif()

# The app's screen drawn by an installed Vellum SDK. Only pulp-jni links the SDK:
# Pulp's own UI and GPU code stay out, so the app has one Skia and one Dawn.
if(ANDROID)
    option(PULP_ANDROID_VELLUM_UI "Link the Android app library against the Vellum SDK" OFF)
    if(PULP_ANDROID_VELLUM_UI AND PULP_ANDROID_UI)
        message(FATAL_ERROR "PULP_ANDROID_VELLUM_UI needs PULP_ANDROID_UI=OFF: "
            "the app can hold only one of Pulp's legacy UI host and Vellum")
    endif()
endif()
