# PulpAndroid.cmake — Android NDK toolchain integration
#
# Configures Oboe audio, ADPF performance hints, Android MIDI, JNI bridge,
# and platform-specific sources when building for Android.
#
# The NDK toolchain file sets ANDROID=TRUE and provides the cross-compilation
# environment. This module layers Pulp-specific configuration on top.

if(NOT ANDROID)
    return()
endif()

message(STATUS "Pulp: Configuring Android platform (API ${ANDROID_NATIVE_API_LEVEL})")

# ── Minimum API Level ──────────────────────────────────────────────────────
# AAudio requires API 26. We enforce this as the floor.
if(ANDROID_NATIVE_API_LEVEL LESS 26)
    message(WARNING "Pulp: ANDROID_NATIVE_API_LEVEL (${ANDROID_NATIVE_API_LEVEL}) < 26. "
                    "Forcing to 26 for AAudio support.")
    set(ANDROID_NATIVE_API_LEVEL 26)
endif()

# ── NEON SIMD ──────────────────────────────────────────────────────────────
# Highway uses NEON on ARM. Ensure it's enabled.
if(NOT DEFINED ANDROID_ARM_NEON OR NOT ANDROID_ARM_NEON)
    set(ANDROID_ARM_NEON TRUE)
endif()

# ── Oboe — Google's C++ audio library (Apache 2.0) ────────────────────────
# Wraps AAudio (API 26+) with automatic fallback to OpenSL ES.
# Single audio backend for Pulp on Android.
set(OBOE_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
FetchContent_Declare(
    oboe
    GIT_REPOSITORY https://github.com/google/oboe.git
    GIT_TAG 1.11.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(oboe)
unset(CMAKE_POLICY_VERSION_MINIMUM CACHE)
# Suppress warnings in third-party Oboe code (NDK 30 Clang is stricter)
if(TARGET oboe)
    target_compile_options(oboe PRIVATE -w)
endif()
set(PULP_HAS_OBOE TRUE)
message(STATUS "Pulp: Oboe audio library enabled (AAudio-first)")

# ── Android-Specific Compile Definitions ───────────────────────────────────
# These are available to all Pulp targets via the platform library.
# Individual subsystems use these to conditionally compile Android code.
add_compile_definitions(PULP_ANDROID_TARGET=1)

# ── Skip Desktop-Only Dependencies on Android ─────────────────────────────
# VST3, AU, LV2 plugin formats are not supported on Android.
# ALSA, JACK, CoreAudio are desktop-only audio backends.
# These are handled by the individual CMakeLists.txt files via ANDROID guards.

# ── Function: Wire Android Sources Into Subsystem Targets ─────────────────
# Called after add_subdirectory() for each subsystem, so targets exist.
function(pulp_wire_android_sources)
    if(NOT ANDROID)
        return()
    endif()

    # -- Audio: Oboe device + ADPF performance hints --
    if(TARGET pulp-audio)
        set(_android_audio_dir "${CMAKE_SOURCE_DIR}/core/audio/platform/android")
        if(EXISTS "${_android_audio_dir}/oboe_device.cpp")
            target_sources(pulp-audio PRIVATE
                ${_android_audio_dir}/oboe_device.cpp
            )
        endif()
        if(EXISTS "${_android_audio_dir}/adpf_hints.cpp")
            target_sources(pulp-audio PRIVATE
                ${_android_audio_dir}/adpf_hints.cpp
            )
        endif()
        if(EXISTS "${_android_audio_dir}/tone_generator.cpp")
            target_sources(pulp-audio PRIVATE
                ${_android_audio_dir}/tone_generator.cpp
            )
        endif()
        if(EXISTS "${_android_audio_dir}/demo_synth.cpp")
            target_sources(pulp-audio PRIVATE
                ${_android_audio_dir}/demo_synth.cpp
            )
        endif()
        target_link_libraries(pulp-audio PRIVATE oboe)
        # Link android lib for ADPF (APerformanceHint*) and ANativeWindow
        target_link_libraries(pulp-audio PRIVATE android log)
        # Platform JNI headers needed by tone_generator.cpp
        # MIDI headers needed by oboe_device.cpp (drain_into integration)
        target_include_directories(pulp-audio PRIVATE
            ${CMAKE_SOURCE_DIR}/core/platform/include
            ${CMAKE_SOURCE_DIR}/core/midi/include
        )
    endif()

    # -- MIDI: Android MIDI API --
    if(TARGET pulp-midi)
        set(_android_midi_dir "${CMAKE_SOURCE_DIR}/core/midi/platform/android")
        if(EXISTS "${_android_midi_dir}/android_midi.cpp")
            target_sources(pulp-midi PRIVATE
                ${_android_midi_dir}/android_midi.cpp
            )
            # Nothing in libpulp.so calls these JNI entry points, so a static
            # link drops android_midi.cpp's object and Java's first MIDI device
            # callback throws UnsatisfiedLinkError. Force-reference them, as
            # core/midi does for the BLE-MIDI natives: that keeps exactly this
            # object, where --whole-archive would pull every pulp-midi object.
            # tools/scripts/check_android_jni_exports.py proves every native
            # the app declares is exported.
            foreach(_android_midi_jni_symbol IN ITEMS
                Java_com_pulp_midi_PulpMidiManager_nativeOnDeviceAdded
                Java_com_pulp_midi_PulpMidiManager_nativeOnDeviceRemoved
                Java_com_pulp_midi_PulpMidiManager_nativeOnMidiReceived
                Java_com_pulp_midi_PulpMidiService_nativeOnVirtualMidiReceived)
                target_link_options(pulp-midi INTERFACE
                    "-Wl,--undefined=${_android_midi_jni_symbol}")
            endforeach()
        endif()
        # AMidi NDK library — only available at API 29+. For minSdk 26, we use
        # the Java MIDI API via JNI instead. Only link amidi if building for API 29+.
        if(ANDROID_NATIVE_API_LEVEL GREATER_EQUAL 29)
            target_link_libraries(pulp-midi PRIVATE amidi)
        endif()
        target_link_libraries(pulp-midi PRIVATE log)
    endif()

    # -- Accessibility: TalkBack bridge (#87) --
    if(TARGET pulp-view)
        set(_android_a11y_dir "${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/android/src")
        if(EXISTS "${_android_a11y_dir}/accessibility_android.cpp")
            target_sources(pulp-view PRIVATE
                ${_android_a11y_dir}/accessibility_android.cpp
            )
        endif()
    endif()

    # -- Platform: permissions, lifecycle, file provider, clipboard --
    # Note: jni_bridge.cpp is NOT added here — it is compiled into the
    # pulp-jni shared library target instead (see root CMakeLists.txt),
    # which links the full target closure. The view motion JNI bridge
    # (integrations/legacy-platform-hosts/android/src/jni_motion.cpp) is also a pulp-jni
    # source, so nothing under core/platform includes a view header.
    # The audio-dependent JNI exports live in
    # core/audio/platform/android/audio_jni.cpp, also compiled only into
    # pulp-jni, so nothing under core/platform includes an audio header.
    if(TARGET pulp-platform)
        set(_android_plat_dir "${CMAKE_SOURCE_DIR}/core/platform/src/android")
        file(GLOB _android_plat_sources "${_android_plat_dir}/*.cpp")
        list(FILTER _android_plat_sources EXCLUDE REGEX "(jni_bridge|ui_off_jni)\\.cpp$")
        if(_android_plat_sources)
            target_sources(pulp-platform PRIVATE ${_android_plat_sources})
        endif()
        target_link_libraries(pulp-platform PRIVATE android log)
        target_include_directories(pulp-platform PUBLIC
            $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/core/platform/include>
        )
    endif()

    # -- Render: Vulkan backend + AChoreographer --
    # The Android app shell (gpu_surface_android.cpp and its JNI bridge) is NOT
    # added here. It drives the view hierarchy, the widget bridge, the state
    # store and the demo synth, so it is compiled into the pulp-jni shared
    # library (root CMakeLists.txt), which links that whole closure. pulp-render
    # keeps only the render-layer Android source, and the
    # render-upward-edge-check ctest keeps it that way.
    if(TARGET pulp-render AND PULP_ENABLE_GPU)
        set(_android_render_dir "${CMAKE_SOURCE_DIR}/integrations/legacy-platform-hosts/android/src")
        if(EXISTS "${_android_render_dir}/choreographer_android.cpp")
            target_sources(pulp-render PRIVATE
                ${_android_render_dir}/choreographer_android.cpp
            )
        endif()
        target_link_libraries(pulp-render PRIVATE android log)
        # The Dawn surface/compute TUs live in pulp-gpu-device; give it the same
        # NDK link it had while those TUs were part of pulp-render.
        if(TARGET pulp-gpu-device)
            target_link_libraries(pulp-gpu-device PRIVATE android log)
        endif()
        target_compile_definitions(pulp-render PRIVATE PULP_VULKAN_BACKEND=1)
    endif()

    message(STATUS "Pulp: Android platform sources wired")
endfunction()
