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
