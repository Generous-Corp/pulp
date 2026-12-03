# In a tree whose UI comes from Vellum, every target the SDK exports reaches
# Dawn only through Vellum's provider library: no exported target may link
# Pulp's static Skia (and the Dawn it carries) or wgpu-native, and the
# build-time WGSL validator, which keeps a static Dawn of its own, must be
# neither exported nor installed.
#
#   -DBUILD_DIR   a configured tree (generated, not necessarily built)
#   -DEXPORT_FILE optional: check this export file instead of the tree's
#
# The control is the export itself: Pulp::gpu-device must be there and link
# Vellum::SkiaDawnProvider, or the file read is not the SDK's export.
if(NOT BUILD_DIR)
    message(FATAL_ERROR "BUILD_DIR is required")
endif()
if(EXPORT_FILE)
    set(_exports "${EXPORT_FILE}")
else()
    file(GLOB _exports "${BUILD_DIR}/CMakeFiles/Export/*/PulpTargets.cmake")
endif()
list(LENGTH _exports _n)
if(NOT _n EQUAL 1)
    message(FATAL_ERROR "expected one generated PulpTargets.cmake, found ${_n}: ${_exports}")
endif()

# Every link item that names Pulp's Skia, a Dawn or wgpu-native. The matcher
# normalizes rather than enumerating spellings: each link list is split into
# items on generator-expression punctuation (keeping "::" and a Windows
# drive's colon), and each item is reduced to the names it carries by
# stripping a -framework or -l flag, the directory (either separator), the
# lib prefix and the library extensions (.a, .so and its versions, .dylib,
# .lib, .dll, .tbd, .framework). A namespaced target carries every segment of
# its name. An item is forbidden when any of its names, case-insensitively,
# starts with skia, dawn, webgpu or wgpu. The one Dawn an export may link,
# Vellum::SkiaDawnProvider, is named exactly and allowed.
function(_pulp_link_item_names item out)
    string(TOLOWER "${item}" _x)
    string(REPLACE "\\" "/" _x "${_x}")
    string(REGEX REPLACE "^-framework[ \t]+" "" _x "${_x}")
    string(REGEX REPLACE "^-l" "" _x "${_x}")
    string(REGEX REPLACE "^.*/" "" _x "${_x}")
    string(REPLACE "::" ";" _segments "${_x}")
    set(_names "")
    foreach(_name IN LISTS _segments)
        string(REGEX REPLACE "^lib" "" _name "${_name}")
        set(_previous "")
        while(NOT _name STREQUAL _previous)
            set(_previous "${_name}")
            string(REGEX REPLACE "\\.(a|so|dylib|lib|dll|tbd|framework|[0-9]+)$" "" _name "${_name}")
        endwhile()
        if(NOT _name STREQUAL "")
            list(APPEND _names "${_name}")
        endif()
    endforeach()
    set(${out} "${_names}" PARENT_SCOPE)
endfunction()

function(_pulp_forbidden_links links out)
    string(REPLACE "::" "@PULP_NS@" _flat "${links}")
    string(REGEX REPLACE "(^|[;<>,:])([A-Za-z]):([/\\])" "\\1\\2@PULP_DRIVE@\\3"
        _flat "${_flat}")
    string(REGEX REPLACE "[$<>,:]" ";" _flat "${_flat}")
    string(REPLACE "@PULP_NS@" "::" _flat "${_flat}")
    string(REPLACE "@PULP_DRIVE@" ":" _flat "${_flat}")
    set(_bad "")
    foreach(_item IN LISTS _flat)
        string(STRIP "${_item}" _item)
        string(TOLOWER "${_item}" _lower)
        if(_item STREQUAL "" OR _lower STREQUAL "vellum::skiadawnprovider")
            continue()
        endif()
        _pulp_link_item_names("${_item}" _names)
        foreach(_name IN LISTS _names)
            if(_name MATCHES "^(skia|dawn|webgpu|wgpu)")
                list(APPEND _bad "${_item}")
                break()
            endif()
        endforeach()
    endforeach()
    set(${out} "${_bad}" PARENT_SCOPE)
endfunction()

file(STRINGS "${_exports}" _lines)

set(_target "")
set(_device_links "")
set(_failures "")
foreach(_line IN LISTS _lines)
    if(_line MATCHES "^add_library\\(Pulp::([A-Za-z0-9_+-]+) ")
        set(_target "Pulp::${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^set_target_properties\\((Pulp::[A-Za-z0-9_+-]+) ")
        set(_target "${CMAKE_MATCH_1}")
    endif()
    if(_line MATCHES "INTERFACE_LINK_LIBRARIES \"([^\"]*)\"")
        set(_links "${CMAKE_MATCH_1}")
        if(_target STREQUAL "Pulp::gpu-device")
            set(_device_links "${_links}")
        endif()
        _pulp_forbidden_links("${_links}" _bad)
        foreach(_item IN LISTS _bad)
            list(APPEND _failures "${_target} links ${_item}")
        endforeach()
    endif()
    if(_line MATCHES "pulp-wgsl-validate")
        list(APPEND _failures "the export names pulp-wgsl-validate")
    endif()
endforeach()
if(NOT _device_links MATCHES "Vellum::SkiaDawnProvider")
    message(FATAL_ERROR "control: Pulp::gpu-device in ${_exports} does not link "
        "Vellum::SkiaDawnProvider (links: '${_device_links}'); this is not a Vellum-UI SDK export")
endif()

# The install scripts are the ones `cmake --install` runs: the tree's root
# cmake_install.cmake and every script it includes, at any depth. Following
# the includes rather than globbing the tree keeps a stray script under the
# build directory (a test's own fixture tree) from being read as installed.
if(NOT EXPORT_FILE)
    set(_root_script "${BUILD_DIR}/cmake_install.cmake")
    if(NOT EXISTS "${_root_script}")
        message(FATAL_ERROR "no cmake_install.cmake at the root of ${BUILD_DIR}")
    endif()
    set(_queue "${_root_script}")
    set(_read "")
    while(_queue)
        list(POP_FRONT _queue _script)
        if(_script IN_LIST _read)
            continue()
        endif()
        if(NOT EXISTS "${_script}")
            message(FATAL_ERROR "an install script includes ${_script}, which does not exist; "
                "the installed set cannot be read")
        endif()
        list(APPEND _read "${_script}")
        file(STRINGS "${_script}" _hits REGEX "pulp-wgsl-validate")
        if(_hits)
            list(APPEND _failures "${_script} installs pulp-wgsl-validate")
        endif()
        file(STRINGS "${_script}" _includes REGEX "include\\(\"[^\"]*cmake_install\\.cmake\"\\)")
        foreach(_line IN LISTS _includes)
            if(_line MATCHES "include\\(\"([^\"]*cmake_install\\.cmake)\"\\)")
                list(APPEND _queue "${CMAKE_MATCH_1}")
            endif()
        endforeach()
    endwhile()
    list(LENGTH _read _scripts_read)
endif()

if(_failures)
    list(JOIN _failures "\n  " _text)
    message(FATAL_ERROR "sdk-export-single-dawn: more than one Dawn could ship:\n  ${_text}")
endif()
if(NOT EXPORT_FILE)
    set(_install_note " by any of ${_scripts_read} install script(s)")
endif()
message(STATUS "sdk-export-single-dawn: ok (Pulp::gpu-device links the provider; no exported target links Pulp's Skia, Dawn or wgpu-native; pulp-wgsl-validate is neither exported nor installed${_install_note})")
