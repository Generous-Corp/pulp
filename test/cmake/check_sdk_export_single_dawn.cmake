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

# Split one generator expression "$<HEAD:VALUE>" at the first ':' that is not
# inside a nested "$<...>". Sets <out_ok> FALSE when <text> is not a single
# balanced generator expression or has no such ':'.
function(_pulp_genex_split text out_ok out_head out_value)
    set(${out_ok} FALSE PARENT_SCOPE)
    string(LENGTH "${text}" _n)
    if(_n LESS 4 OR NOT text MATCHES "^\\$<" OR NOT text MATCHES ">$")
        return()
    endif()
    math(EXPR _last "${_n} - 1")
    set(_depth 0)
    set(_colon -1)
    set(_i 0)
    while(_i LESS _n)
        string(SUBSTRING "${text}" ${_i} 2 _pair)
        string(SUBSTRING "${text}" ${_i} 1 _c)
        if(_pair STREQUAL "$<")
            math(EXPR _depth "${_depth} + 1")
            math(EXPR _i "${_i} + 2")
            continue()
        elseif(_c STREQUAL ">")
            math(EXPR _depth "${_depth} - 1")
            if(_depth EQUAL 0 AND NOT _i EQUAL _last)
                return()  # the outer expression closes before the end
            endif()
        elseif(_c STREQUAL ":" AND _depth EQUAL 1 AND _colon EQUAL -1)
            set(_colon ${_i})
        endif()
        math(EXPR _i "${_i} + 1")
    endwhile()
    if(NOT _depth EQUAL 0 OR _colon EQUAL -1)
        return()
    endif()
    math(EXPR _head_len "${_colon} - 2")
    math(EXPR _value_at "${_colon} + 1")
    math(EXPR _value_len "${_last} - ${_value_at}")
    string(SUBSTRING "${text}" 2 ${_head_len} _head)
    string(SUBSTRING "${text}" ${_value_at} ${_value_len} _value)
    set(${out_ok} TRUE PARENT_SCOPE)
    set(${out_head} "${_head}" PARENT_SCOPE)
    set(${out_value} "${_value}" PARENT_SCOPE)
endfunction()

function(_pulp_link_item_value item out)
    set(_value "${item}")
    # Keep only the value carried by a generator expression. The condition,
    # however deeply nested ($<$<AND:$<CONFIG:SkiaDebug>,...>:...>), is not a
    # link: CONFIG:SkiaDebug does not name a library called SkiaDebug.
    while(TRUE)
        _pulp_genex_split("${_value}" _ok _head _inner)
        if(NOT _ok)
            break()
        endif()
        set(_value "${_inner}")
    endwhile()
    set(${out} "${_value}" PARENT_SCOPE)
endfunction()

function(_pulp_link_items links out)
    # CMake splits a list on every ';', including one inside a generator
    # expression ($<$<CONFIG:X>:a;b>). Rejoin the pieces until each item's
    # "$<" and ">" balance, then unwrap it.
    set(_items "")
    set(_pending "")
    set(_have_pending FALSE)
    foreach(_raw IN LISTS links)
        if(_have_pending)
            set(_pending "${_pending};${_raw}")
        else()
            set(_pending "${_raw}")
            set(_have_pending TRUE)
        endif()
        string(REGEX MATCHALL "\\$<" _opens "${_pending}")
        string(REGEX MATCHALL ">" _closes "${_pending}")
        list(LENGTH _opens _open_count)
        list(LENGTH _closes _close_count)
        if(_open_count GREATER _close_count)
            continue()
        endif()
        _pulp_link_item_value("${_pending}" _item)
        if(NOT _item STREQUAL _pending AND _item MATCHES ";")
            # The unwrapped value is itself a list, which may hold further
            # generator expressions: split and unwrap it the same way.
            _pulp_link_items("${_item}" _item)
        endif()
        list(APPEND _items "${_item}")
        set(_have_pending FALSE)
    endforeach()
    if(_have_pending)
        list(APPEND _items "${_pending}")  # unbalanced: match it as written
    endif()
    set(${out} "${_items}" PARENT_SCOPE)
endfunction()

function(_pulp_forbidden_links links out)
    _pulp_link_items("${links}" _items)
    set(_bad "")
    foreach(_item IN LISTS _items)
        string(STRIP "${_item}" _item)
        if(_item STREQUAL "" OR _item STREQUAL "Vellum::SkiaDawnProvider")
            continue()
        endif()
        # A comma is a separator inside linker flags such as -Wl,-lskia;
        # preserve that existing export spelling while retaining namespaces
        # and Windows drive letters.
        string(REPLACE "::" "@PULP_NS@" _flat "${_item}")
        string(REGEX REPLACE "(^|[;<>,:])([A-Za-z]):([/\\])" "\\1\\2@PULP_DRIVE@\\3"
            _flat "${_flat}")
        string(REGEX REPLACE "[$<>,:]" ";" _flat "${_flat}")
        string(REPLACE "@PULP_NS@" "::" _flat "${_flat}")
        string(REPLACE "@PULP_DRIVE@" ":" _flat "${_flat}")
        set(_found FALSE)
        foreach(_part IN LISTS _flat)
            _pulp_link_item_names("${_part}" _names)
            foreach(_name IN LISTS _names)
                if(_name MATCHES "^(skia|dawn|webgpu|wgpu)")
                    set(_found TRUE)
                    break()
                endif()
            endforeach()
            if(_found)
                break()
            endif()
        endforeach()
        if(_found)
            list(APPEND _bad "${_item}")
        endif()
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
_pulp_link_items("${_device_links}" _device_items)
list(FIND _device_items "Vellum::SkiaDawnProvider" _provider_index)
if(_provider_index EQUAL -1)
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
