add_library(pulp-platform)
add_library(pulp::platform ALIAS pulp-platform)

target_include_directories(pulp-platform
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_sources(pulp-platform PRIVATE
    src/platform.cpp
    src/binary_unique_name.cpp
    src/main_thread.cpp
    src/popup_window.cpp
    src/file_drag.cpp
    src/alert.cpp
    src/dialog_session.cpp
    src/file_dialog_async.cpp
    src/open_url.cpp
    src/popup_menu_async.cpp
    src/file_dialog_stub.cpp
    src/reveal_in_file_manager.cpp
    src/popup_menu_stub.cpp
    src/permissions.cpp
    src/registry.cpp
    src/clipboard_common.cpp
    src/environment.cpp
    src/special_dir.cpp
    src/dbus.cpp
)

# Platform-specific UI services and child process
if(APPLE AND NOT IOS)
    target_sources(pulp-platform PRIVATE
        platform/mac/alert_mac.mm
        platform/mac/clipboard_mac.mm
        platform/mac/file_dialog_async_mac.mm
        platform/mac/file_dialog_mac.mm
        platform/mac/popup_menu_mac.mm
        platform/mac/reveal_mac.mm
        platform/mac/environment_mac.mm
        platform/mac/popup_window_mac.mm
        platform/mac/file_drag_mac.mm
        platform/mac/objc_unique_class_mac.mm
        platform/mac/view_fill_mac.mm
        platform/posix/child_process_posix.cpp
    )
    target_link_libraries(pulp-platform PRIVATE
        "-framework Cocoa"
        "-framework CoreFoundation"
        "-framework UniformTypeIdentifiers"
    )
elseif(IOS)
    # iOS: UIKit-backed clipboard; posix_spawn works (addchdir_np is
    # gated inside child_process_posix.cpp via TargetConditionals).
    # File dialogs and popup menus fall through to the stubs.
    target_sources(pulp-platform PRIVATE
        platform/ios/clipboard_ios.mm
        platform/ios/environment_ios.mm
        platform/ios/permissions_ios.mm
        platform/mac/objc_unique_class_mac.mm
        platform/posix/child_process_posix.cpp
    )
    # PUBLIC so downstream test binaries can branch on the same define as the
    # backend TU — otherwise the test expecting has_platform_backend()==true
    # silently takes the desktop code path.
    target_compile_definitions(pulp-platform PUBLIC PULP_PERMISSIONS_HAS_BACKEND=1)
    target_link_libraries(pulp-platform PRIVATE
        "-framework UIKit"
        "-framework CoreFoundation"
        "-framework UniformTypeIdentifiers"
        "-framework AVFoundation"
        "-framework CoreBluetooth"
        "-framework UserNotifications"
    )
elseif(WIN32)
    target_sources(pulp-platform PRIVATE
        platform/win/clipboard_win.cpp
        platform/win/file_dialog_win.cpp
        platform/win/open_url_win.cpp
        platform/win/child_process_win.cpp
        platform/win/environment_win.cpp
    )
    # ole32: COM (CoInitializeEx/CoCreateInstance/CoTaskMemFree) for the
    # IFileDialog file-dialog backend in file_dialog_win.cpp.
    target_link_libraries(pulp-platform PRIVATE user32 advapi32 ole32 shell32)
elseif(ANDROID)
    # Android platform sources wired via PulpAndroid.cmake → pulp_wire_android_sources()
    # The Android permissions_backend.cpp (picked up by that glob) defines
    # PULP_PERMISSIONS_HAS_BACKEND via the compile definition below so the
    # desktop fallback in src/permissions.cpp compiles out.
    target_sources(pulp-platform PRIVATE
        platform/posix/child_process_posix.cpp
    )
    # PUBLIC so downstream test binaries can branch on the same define as the
    # backend TU — otherwise the test expecting has_platform_backend()==true
    # silently takes the desktop code path.
    target_compile_definitions(pulp-platform PUBLIC PULP_PERMISSIONS_HAS_BACKEND=1)
elseif(UNIX AND NOT APPLE)
    target_sources(pulp-platform PRIVATE
        platform/linux/clipboard_linux.cpp
        platform/linux/environment_linux.cpp
        platform/linux/file_dialog_portal_linux.cpp
        platform/linux/open_url_linux.cpp
        platform/posix/child_process_posix.cpp
    )
    # dbus.cpp dlopen's libdbus-1 at runtime — needs libdl for dlopen/dlsym.
    target_link_libraries(pulp-platform PRIVATE ${CMAKE_DL_LIBS})
endif()

if(NOT APPLE)
    # The main thread is a host's: scopes and timers run through the
    # HostRunLoop an adapter registers.
    target_sources(pulp-platform PRIVATE src/main_thread_host.cpp)
    if(WIN32)
        # No host loop to lend on Windows: a message-only window stands in.
        target_sources(pulp-platform PRIVATE src/main_thread_win32.cpp)
    endif()
endif()

if(NOT (APPLE AND NOT IOS))
    target_sources(pulp-platform PRIVATE
        src/file_drag_stub.cpp
        src/platform_dialogs_stub.cpp
    )
endif()

if(NOT (APPLE AND NOT IOS))
    target_sources(pulp-platform PRIVATE src/popup_window_stub.cpp)
endif()

# Public-header manifest: every header this target ships, relative to this
# directory. The Vellum closure exports exactly these (plus what they include),
# and the closure tool refuses a header under include/ that is not listed.
set(PULP_PLATFORM_UNIT_HEADERS
    include/pulp/platform/alert.hpp
    include/pulp/platform/binary_unique_name.hpp
    include/pulp/platform/android/jni.hpp
    include/pulp/platform/android/motion_bridge.h
    include/pulp/platform/child_process.hpp
    include/pulp/platform/clipboard.hpp
    include/pulp/platform/dbus.hpp
    include/pulp/platform/detect.hpp
    include/pulp/platform/device_capability.hpp
    include/pulp/platform/dialog_session.hpp
    include/pulp/platform/environment.hpp
    include/pulp/platform/file_dialog.hpp
    include/pulp/platform/file_drag.hpp
    include/pulp/platform/gpu_fwd.hpp
    include/pulp/platform/main_thread.hpp
    include/pulp/platform/native_handle.hpp
    include/pulp/platform/objc_unique_class.hpp
    include/pulp/platform/open_url.hpp
    include/pulp/platform/permissions.hpp
    include/pulp/platform/platform.hpp
    include/pulp/platform/popup_menu.hpp
    include/pulp/platform/popup_window.hpp
    include/pulp/platform/progress_parser.hpp
    include/pulp/platform/reveal_in_file_manager.hpp
    include/pulp/platform/special_dir.hpp
    include/pulp/platform/test_visibility.hpp
    include/pulp/platform/view_fill.hpp
    include/pulp/platform/win/registry.hpp
    include/pulp/platform/win/text_convert.hpp
    include/pulp/platform/win32_sane.hpp
)
set_property(TARGET pulp-platform PROPERTY PULP_UNIT_HEADERS ${PULP_PLATFORM_UNIT_HEADERS})
