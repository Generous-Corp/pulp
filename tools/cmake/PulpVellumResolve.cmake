# Find or fetch the Vellum SDK a configure needs.
#
# Vellum is resolved only when it is asked for: PULP_UI=vellum, or one of the
# integration options in _PULP_VELLUM_REQUEST_OPTIONS ON. Otherwise
# this module does nothing, touches no network and needs no Python.
#
# Settings
#   PULP_UI       vellum | none, from -D or the environment (the same variable
#                 and values setup.sh reads); a later change to the environment
#                 value applies to an existing build directory. Unset asks for
#                 nothing. vellum turns PULP_ENABLE_PULP_VELLUM on, and back on
#                 whatever none turned off; none turns every integration option
#                 off, so nothing is found or fetched and editor-less plug-ins
#                 build.
#   PULP_VELLUM   pinned (default) | latest | vX.Y.Z, from -D, the environment,
#                 or a top-level `vellum = "..."` key in the project's
#                 pulp.toml, in that order. pinned is the pulp.lock release this Pulp was
#                 tested with; latest is the newest published non-prerelease
#                 release with an SDK for the target, looked up at most once a day
#                 per build directory (-DPULP_VELLUM_REFRESH=ON looks again).
#                 latest and a tag are checked for integrity (the release's
#                 SHA256SUMS and the digests GitHub records), not for who
#                 published them; pinned is also anchored by pulp.lock.
#
# Order of precedence
#   1. A Vellum SDK the developer points at: Vellum_DIR, or a CMAKE_PREFIX_PATH
#      entry (cache, variable or environment) holding lib/cmake/Vellum. One
#      warning when its version differs from pulp.lock; a different major
#      version stops configure. A prefix-path SDK is forgotten once its entry
#      is gone.
#   2. The selected release, already staged under
#      ~/.local/share/pulp/vellum/<tag> (PULP_VELLUM_SDK_ROOT overrides).
#   3. The selected release, fetched by tools/scripts/bundle_vellum_sdk.py, the
#      helper setup.sh uses, into the archive cache ~/.cache/pulp/vellum-sdk
#      (PULP_VELLUM_SDK_CACHE overrides) and verified: pinned against
#      pulp.lock's sdk_digest and the release's SHA256SUMS; latest and a tag
#      against an immutable release's SHA256SUMS and GitHub's asset digests.
#      The helper holds a lock on the staging root while it stages.
#
# pulp.lock lists the platforms the pinned release publishes an SDK for, and each
# target uses only its own entry. A target with no entry and no
# developer-supplied SDK stops configure with one line naming the target and the
# platforms that are pinned.

include_guard(GLOBAL)

set(_PULP_VELLUM_RESOLVE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." CACHE INTERNAL "")
# The options that build a Vellum integration, and so ask for a Vellum SDK.
# Sub-options of an integration (PULP_ENABLE_PULP_VELLUM_SCRIPTED) are not
# requests: they default ON and only matter once their integration is built.
set(_PULP_VELLUM_REQUEST_OPTIONS
    PULP_ENABLE_PULP_VELLUM
    PULP_ENABLE_PULP_VELLUM_AUDIO
    PULP_ENABLE_PULP_VELLUM_COMPONENTS
    PULP_ENABLE_PULP_VELLUM_SCENE
    PULP_ENABLE_PULP_VELLUM_RENDERER3D
    PULP_ENABLE_PULP_VELLUM_GRAPH
    PULP_UI_FROM_VELLUM_IN_TREE
    PULP_ANDROID_VELLUM_UI
    CACHE INTERNAL "")

# _pulp_vellum_requested(<out-any> <out-explicit-list>)
# Whether any Vellum option is ON, and which.
function(_pulp_vellum_requested out_any out_list)
    set(_on "")
    foreach(_var IN LISTS _PULP_VELLUM_REQUEST_OPTIONS)
        if(${_var})
            list(APPEND _on "${_var}")
        endif()
    endforeach()
    if(_on)
        set(${out_any} TRUE PARENT_SCOPE)
    else()
        set(${out_any} FALSE PARENT_SCOPE)
    endif()
    set(${out_list} "${_on}" PARENT_SCOPE)
endfunction()

# _pulp_vellum_config_version(<config-dir> <out>)
function(_pulp_vellum_config_version dir out)
    set(_version "")
    if(EXISTS "${dir}/VellumConfigVersion.cmake")
        file(STRINGS "${dir}/VellumConfigVersion.cmake" _lines REGEX "set\\(PACKAGE_VERSION \"")
        if(_lines MATCHES "set\\(PACKAGE_VERSION \"([^\"]+)\"")
            set(_version "${CMAKE_MATCH_1}")
        endif()
    endif()
    set(${out} "${_version}" PARENT_SCOPE)
endfunction()

# _pulp_vellum_forget(<sdk-root>)
# Unset the Vellum*_DIR entries find_package cached inside <sdk-root>.
function(_pulp_vellum_forget root)
    if(root STREQUAL "")
        return()
    endif()
    get_cmake_property(_cached CACHE_VARIABLES)
    foreach(_var IN LISTS _cached)
        if(_var MATCHES "^Vellum[A-Za-z0-9]*_DIR$")
            string(FIND "${${_var}}" "${root}" _at)
            if(_at EQUAL 0)
                unset(${_var} CACHE)
            endif()
        endif()
    endforeach()
endfunction()

# _pulp_vellum_user_sdk(<out-dir>)
# The Vellum package directory the developer supplied, or empty. A Vellum_DIR
# that find_package cached from a CMAKE_PREFIX_PATH entry is not an explicit
# choice: once that entry is gone it is forgotten and Vellum is resolved again.
function(_pulp_vellum_user_sdk out)
    set(${out} "" PARENT_SCOPE)
    if(Vellum_DIR AND NOT Vellum_DIR STREQUAL "${_PULP_VELLUM_RESOLVED_DIR}"
       AND NOT Vellum_DIR STREQUAL "${_PULP_VELLUM_USER_PREFIX_DIR}"
       AND EXISTS "${Vellum_DIR}/VellumConfig.cmake")
        set(${out} "${Vellum_DIR}" PARENT_SCOPE)
        return()
    endif()
    set(_entries ${CMAKE_PREFIX_PATH})
    if(DEFINED ENV{CMAKE_PREFIX_PATH})
        string(REPLACE ":" ";" _env_entries "$ENV{CMAKE_PREFIX_PATH}")
        list(APPEND _entries ${_env_entries})
    endif()
    foreach(_prefix IN LISTS _entries)
        foreach(_rel "lib/cmake/Vellum" "share/Vellum/cmake" "cmake" ".")
            get_filename_component(_dir "${_prefix}/${_rel}" ABSOLUTE)
            if(EXISTS "${_dir}/VellumConfig.cmake")
                set(_PULP_VELLUM_USER_PREFIX_DIR "${_dir}" CACHE INTERNAL "")
                set(${out} "${_dir}" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endforeach()
    if(_PULP_VELLUM_USER_PREFIX_DIR)
        get_filename_component(_root "${_PULP_VELLUM_USER_PREFIX_DIR}/../../.." ABSOLUTE)
        _pulp_vellum_forget("${_root}")
        if(Vellum_DIR STREQUAL _PULP_VELLUM_USER_PREFIX_DIR)
            unset(Vellum_DIR CACHE)
        endif()
        set(_PULP_VELLUM_USER_PREFIX_DIR "" CACHE INTERNAL "")
    endif()
endfunction()

# _pulp_vellum_selection(<out>)
# PULP_VELLUM from -D, then the environment, then the project's pulp.toml.
function(_pulp_vellum_selection out)
    set(_value "${PULP_VELLUM}")
    set(_from "-DPULP_VELLUM")
    if(_value STREQUAL "" AND DEFINED ENV{PULP_VELLUM})
        set(_value "$ENV{PULP_VELLUM}")
        set(_from "the PULP_VELLUM environment variable")
    endif()
    if(_value STREQUAL "" AND EXISTS "${CMAKE_SOURCE_DIR}/pulp.toml")
        # Only a top-level key: the first [table] header ends the search.
        file(STRINGS "${CMAKE_SOURCE_DIR}/pulp.toml" _lines)
        foreach(_line IN LISTS _lines)
            if(_line MATCHES "^[ \t]*\\[")
                break()
            endif()
            if(_line MATCHES "^[ \t]*vellum[ \t]*=[ \t]*\"([^\"]*)\"")
                set(_value "${CMAKE_MATCH_1}")
                set(_from "pulp.toml")
                break()
            endif()
        endforeach()
    endif()
    if(_value STREQUAL "")
        set(_value "pinned")
    endif()
    if(NOT _value MATCHES "^(pinned|latest|v[0-9]+\\.[0-9]+\\.[0-9]+)$")
        message(FATAL_ERROR
            "Pulp: PULP_VELLUM='${_value}' (from ${_from}) is not pinned, latest or a release tag such as v1.2.3")
    endif()
    set(${out} "${_value}" PARENT_SCOPE)
endfunction()

# _pulp_vellum_staged(<prefix> <tag> <expected-digest-or-empty> <out-sdk-dir>)
# The staged SDK directory when a completed staging of <tag> is present (and,
# when a digest is given, recorded that digest); otherwise empty. A staging
# without a whole-archive pulp-sdk-manifest.txt predates it and is not
# complete: bundle_vellum_sdk.py stages it again, so an install can re-check
# its copy.
function(_pulp_vellum_staged prefix tag digest out)
    set(${out} "" PARENT_SCOPE)
    string(REGEX REPLACE "^v" "" _version "${tag}")
    set(_root "${prefix}/share/pulp/vellum-sdk/${_version}")
    if(EXISTS "${prefix}/share/pulp/.vellum-sdk-publish-pending"
       OR NOT EXISTS "${_root}/pulp-sdk-digest.txt"
       OR NOT EXISTS "${_root}/pulp-sdk-manifest.txt"
       OR NOT EXISTS "${_root}/sdk/lib/cmake/Vellum/VellumConfig.cmake")
        return()
    endif()
    file(READ "${_root}/pulp-sdk-digest.txt" _recorded)
    string(STRIP "${_recorded}" _recorded)
    if(_recorded STREQUAL "" OR (NOT digest STREQUAL "" AND NOT _recorded STREQUAL digest))
        return()
    endif()
    # A manifest of the whole archive that records modes (v3) for the archive the marker names; an
    # older one covers only sdk/, and one for another archive lists other files.
    file(STRINGS "${_root}/pulp-sdk-manifest.txt" _head LIMIT_COUNT 1)
    if(NOT _head STREQUAL "pulp.vellum-sdk-manifest.v3\t${_recorded}")
        return()
    endif()
    set(${out} "${_root}/sdk" PARENT_SCOPE)
endfunction()

# _pulp_vellum_use(<sdk-dir>)
# Point find_package(Vellum) and its sibling packages at <sdk-dir>.
macro(_pulp_vellum_use _sdk)
    if(DEFINED _PULP_VELLUM_RESOLVED_SDK AND NOT _PULP_VELLUM_RESOLVED_SDK STREQUAL "${_sdk}")
        # A different release was chosen: forget package directories that
        # find_package cached from the previous one.
        _pulp_vellum_forget("${_PULP_VELLUM_RESOLVED_SDK}")
    endif()
    set(_PULP_VELLUM_RESOLVED_SDK "${_sdk}" CACHE INTERNAL "")
    set(_PULP_VELLUM_RESOLVED_DIR "${_sdk}/lib/cmake/Vellum" CACHE INTERNAL "")
    set(Vellum_DIR "${_sdk}/lib/cmake/Vellum" CACHE PATH "The directory containing VellumConfig.cmake" FORCE)
    list(PREPEND CMAKE_PREFIX_PATH "${_sdk}")
endmacro()

# _pulp_vellum_user_dir(<out> <environment-variable> <path-below-home>)
# The directory the variable names, or the default below the user's home. A
# Windows shell other than Git Bash sets USERPROFILE and no HOME. The result has
# forward slashes: _pulp_vellum_use is a macro, so the backslashes of a Windows
# path would be read again as escapes.
function(_pulp_vellum_user_dir out variable below_home)
    set(_dir "$ENV{${variable}}")
    if(_dir STREQUAL "")
        set(_home "$ENV{HOME}")
        if(_home STREQUAL "")
            set(_home "$ENV{USERPROFILE}")
        endif()
        if(_home STREQUAL "")
            message(FATAL_ERROR
                "PULP_UI=vellum keeps the Vellum SDK below your home directory, but neither HOME nor "
                "USERPROFILE is set. Set one of them, or set ${variable} to a directory.")
        endif()
        set(_dir "${_home}/${below_home}")
    endif()
    cmake_path(SET _dir "${_dir}")
    set(${out} "${_dir}" PARENT_SCOPE)
endfunction()

# _pulp_vellum_fetch(<request> <label> <out-tag> <out-sdk-dir>)
# Stage <request> (pinned, latest or a tag) through the shared helper; <label>
# names it in messages. Stops configure on failure.
function(_pulp_vellum_fetch selection label out_tag out_sdk)
    _pulp_vellum_user_dir(_cache PULP_VELLUM_SDK_CACHE ".cache/pulp/vellum-sdk")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR
            "Pulp: fetching the Vellum SDK needs Python 3. Install python3, or configure "
            "with -DPULP_UI=none to build without editors.")
    endif()
    # The helper verifies and stages under a lock on the staging root, which
    # setup.sh takes too, so concurrent configures and setup runs stage once.
    set(_command "${Python3_EXECUTABLE}" "${_PULP_VELLUM_RESOLVE_ROOT}/tools/scripts/bundle_vellum_sdk.py")
    set(_result "${CMAKE_BINARY_DIR}/pulp-vellum-resolve.json")
    file(REMOVE "${_result}")
    message(STATUS "Pulp: staging or verifying Vellum ${label} in ${_PULP_VELLUM_SDK_ROOT}")
    execute_process(
        COMMAND ${_command}
            --vellum "${selection}"
            --lock "${PULP_VELLUM_LOCK_FILE}"
            --platform "${PULP_VELLUM_LOCK_PLATFORM}"
            --cache-dir "${_cache}"
            --prefix-root "${_PULP_VELLUM_SDK_ROOT}"
            --integrations "${_PULP_VELLUM_RESOLVE_ROOT}/integrations"
            --result "${_result}"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _out
        TIMEOUT 1800)
    if(NOT _rc EQUAL 0 OR NOT EXISTS "${_result}")
        string(STRIP "${_out}" _out)
        string(REGEX REPLACE ".*\n" "" _reason "${_out}")
        string(REGEX REPLACE "^bundle-vellum-sdk: " "" _reason "${_reason}")
        if(_reason STREQUAL "")
            set(_reason "the fetch helper exited with ${_rc}")
        endif()
        # The helper's own reason says what to do (fetch with network access,
        # or remove a staging it refused); it is not restated here.
        message(FATAL_ERROR
            "Pulp: Vellum ${label} could not be staged or verified: ${_reason}. "
            "If it needs a download, configure again with network access; "
            "add -DPULP_UI=none to build without editors.")
    endif()
    file(READ "${_result}" _json)
    string(JSON _tag GET "${_json}" tag)
    string(JSON _sdk GET "${_json}" sdk_dir)
    set(${out_tag} "${_tag}" PARENT_SCOPE)
    set(${out_sdk} "${_sdk}" PARENT_SCOPE)
endfunction()

# _pulp_vellum_enable()
# Under PULP_UI=vellum: the bridge on, and every option PULP_UI=none turned off
# back on.
macro(_pulp_vellum_enable)
    if(PULP_UI STREQUAL "vellum")
        foreach(_pulp_vellum_option PULP_ENABLE_PULP_VELLUM ${_PULP_VELLUM_TURNED_OFF})
            set(${_pulp_vellum_option} ON CACHE BOOL "" FORCE)
        endforeach()
        set(_PULP_VELLUM_TURNED_OFF "" CACHE INTERNAL "")
    endif()
endmacro()

# pulp_resolve_vellum()
# Run once from the top-level CMakeLists.txt before any Vellum option is read.
macro(pulp_resolve_vellum)
    # -D wins on the configure that sets it. After that, a changed PULP_UI in
    # the environment wins too, so `PULP_UI=none pulp build` in an existing
    # build directory turns Vellum off instead of keeping the cached value.
    if(NOT DEFINED CACHE{_PULP_UI_ENV_SEEN})
        if(NOT DEFINED CACHE{PULP_UI})
            set(PULP_UI "$ENV{PULP_UI}" CACHE STRING
                "UI provider: vellum or none (empty: Vellum only when a PULP_ENABLE_PULP_VELLUM* option is ON)")
        endif()
    elseif(DEFINED ENV{PULP_UI} AND NOT "$ENV{PULP_UI}" STREQUAL "${_PULP_UI_ENV_SEEN}")
        message(STATUS "Pulp: PULP_UI=$ENV{PULP_UI} from the environment")
        set(PULP_UI "$ENV{PULP_UI}" CACHE STRING
            "UI provider: vellum or none (empty: Vellum only when a PULP_ENABLE_PULP_VELLUM* option is ON)" FORCE)
    endif()
    set(_PULP_UI_ENV_SEEN "$ENV{PULP_UI}" CACHE INTERNAL "")
    set_property(CACHE PULP_UI PROPERTY STRINGS ";vellum;none")
    if(NOT PULP_UI MATCHES "^(|vellum|none)$")
        message(FATAL_ERROR "Pulp: PULP_UI='${PULP_UI}' is not vellum or none")
    endif()
    set(PULP_VELLUM "" CACHE STRING
        "Vellum release: pinned (pulp.lock), latest, or a tag such as v1.2.3 (empty: environment, pulp.toml, then pinned)")
    option(PULP_VELLUM_REFRESH
        "Look PULP_VELLUM=latest up again on this configure instead of using the day-old answer (turns itself off)" OFF)

    _pulp_vellum_requested(_pulp_vellum_any _pulp_vellum_on)
    if(PULP_UI STREQUAL "none")
        foreach(_pulp_vellum_option IN LISTS _pulp_vellum_on)
            message(STATUS "Pulp: PULP_UI=none turns ${_pulp_vellum_option} off")
            set(${_pulp_vellum_option} OFF CACHE BOOL "" FORCE)
        endforeach()
        # Remember what was on, so going back to PULP_UI=vellum restores it.
        set(_pulp_vellum_off ${_PULP_VELLUM_TURNED_OFF} ${_pulp_vellum_on})
        list(REMOVE_DUPLICATES _pulp_vellum_off)
        set(_PULP_VELLUM_TURNED_OFF "${_pulp_vellum_off}" CACHE INTERNAL "")
    elseif(PULP_UI STREQUAL "vellum" OR _pulp_vellum_any)
        _pulp_vellum_user_sdk(_pulp_vellum_user)
        include("${_PULP_VELLUM_RESOLVE_ROOT}/tools/cmake/PulpVellumLock.cmake")
        if(_pulp_vellum_user)
            _pulp_vellum_config_version("${_pulp_vellum_user}" _pulp_vellum_user_version)
            string(REGEX REPLACE "^v" "" _pulp_vellum_pin "${PULP_VELLUM_tag}")
            string(REGEX REPLACE "\\..*" "" _pulp_vellum_pin_major "${_pulp_vellum_pin}")
            string(REGEX REPLACE "\\..*" "" _pulp_vellum_user_major "${_pulp_vellum_user_version}")
            if(NOT _pulp_vellum_user_version STREQUAL "" AND
               NOT _pulp_vellum_user_major STREQUAL _pulp_vellum_pin_major)
                message(FATAL_ERROR
                    "Pulp: the Vellum SDK at ${_pulp_vellum_user} is version ${_pulp_vellum_user_version}; "
                    "this Pulp needs Vellum ${_pulp_vellum_pin_major}.x (pulp.lock pins ${PULP_VELLUM_tag}). "
                    "Point Vellum_DIR at a ${_pulp_vellum_pin_major}.x SDK, or drop it to use the pinned one.")
            elseif(NOT _pulp_vellum_user_version STREQUAL _pulp_vellum_pin)
                message(WARNING
                    "Pulp: using the Vellum SDK at ${_pulp_vellum_user} (version "
                    "'${_pulp_vellum_user_version}'); this Pulp was tested with Vellum "
                    "${PULP_VELLUM_tag} (pulp.lock)")
            endif()
            # A Vellum_DIR this module set for an earlier release would shadow
            # an SDK the developer named through CMAKE_PREFIX_PATH.
            if(_PULP_VELLUM_RESOLVED_DIR AND Vellum_DIR STREQUAL _PULP_VELLUM_RESOLVED_DIR)
                unset(Vellum_DIR CACHE)
            endif()
            set(_PULP_VELLUM_RESOLVED_SDK "" CACHE INTERNAL "")
            set(_PULP_VELLUM_RESOLVED_DIR "" CACHE INTERNAL "")
            _pulp_vellum_enable()
        elseif(PULP_VELLUM_sdk_digest STREQUAL "")
            string(REPLACE ";" ", " _pulp_vellum_on_text "${_pulp_vellum_on}")
            if(_pulp_vellum_on_text STREQUAL "")
                set(_pulp_vellum_on_text "PULP_UI=vellum")
            endif()
            string(REPLACE ";" ", " _pulp_vellum_have "${PULP_VELLUM_LOCK_SDK_PLATFORMS}")
            if(_pulp_vellum_have STREQUAL "")
                set(_pulp_vellum_have "no platform")
            endif()
            message(FATAL_ERROR
                "Pulp: ${_pulp_vellum_on_text} needs a Vellum SDK and none is prebuilt for "
                "${PULP_VELLUM_LOCK_PLATFORM} (Vellum ${PULP_VELLUM_tag} is pinned for: "
                "${_pulp_vellum_have}); set Vellum_DIR to one, or add -DPULP_UI=none.")
        else()
            _pulp_vellum_selection(_pulp_vellum_selection)
            _pulp_vellum_user_dir(_PULP_VELLUM_SDK_ROOT PULP_VELLUM_SDK_ROOT ".local/share/pulp/vellum")
            # latest is looked up at most once a day per build directory, so a
            # reconfigure does not spend a GitHub API call.
            set(_pulp_vellum_tag "")
            set(_pulp_vellum_digest "")
            set(_pulp_vellum_anchored FALSE)
            if(_pulp_vellum_selection STREQUAL "pinned")
                set(_pulp_vellum_tag "${PULP_VELLUM_tag}")
                set(_pulp_vellum_digest "${PULP_VELLUM_sdk_digest}")
            elseif(_pulp_vellum_selection STREQUAL "latest")
                string(TIMESTAMP _pulp_vellum_now "%s" UTC)
                if(NOT PULP_VELLUM_REFRESH AND DEFINED _PULP_VELLUM_LATEST_TAG
                   AND DEFINED _PULP_VELLUM_LATEST_AT)
                    math(EXPR _pulp_vellum_age "${_pulp_vellum_now} - ${_PULP_VELLUM_LATEST_AT}")
                    if(_pulp_vellum_age LESS 86400)
                        set(_pulp_vellum_tag "${_PULP_VELLUM_LATEST_TAG}")
                    endif()
                endif()
            else()
                set(_pulp_vellum_tag "${_pulp_vellum_selection}")
            endif()
            if(_pulp_vellum_tag STREQUAL PULP_VELLUM_tag)
                set(_pulp_vellum_digest "${PULP_VELLUM_sdk_digest}")
                set(_pulp_vellum_anchored TRUE)
            endif()
            # Whether this configure asks the release listing (latest, no fresh answer).
            set(_pulp_vellum_lookup FALSE)
            if(_pulp_vellum_selection STREQUAL "latest" AND _pulp_vellum_tag STREQUAL "")
                set(_pulp_vellum_lookup TRUE)
            endif()
            set(_pulp_vellum_sdk "")
            # The pinned release is never taken from the marker alone: pulp.lock
            # anchors its staging manifest (vellum.sdk_manifest_digest), and the
            # helper re-hashes the staged tree against it (no network when it is
            # already staged) before configure loads anything from it.
            if(NOT _pulp_vellum_tag STREQUAL "" AND NOT _pulp_vellum_anchored)
                set(_pulp_vellum_stage_dir "${_PULP_VELLUM_SDK_ROOT}")
                if(NOT PULP_VELLUM_LOCK_PLATFORM STREQUAL "darwin-arm64")
                    string(APPEND _pulp_vellum_stage_dir "/${PULP_VELLUM_LOCK_PLATFORM}")
                endif()
                _pulp_vellum_staged("${_pulp_vellum_stage_dir}/${_pulp_vellum_tag}"
                    "${_pulp_vellum_tag}" "${_pulp_vellum_digest}" _pulp_vellum_sdk)
            endif()
            if(_pulp_vellum_sdk STREQUAL "")
                set(_pulp_vellum_request "${_pulp_vellum_selection}")
                set(_pulp_vellum_label "(${_pulp_vellum_selection})")
                if(NOT _pulp_vellum_tag STREQUAL "")
                    set(_pulp_vellum_request "${_pulp_vellum_tag}")
                    if(NOT _pulp_vellum_tag STREQUAL _pulp_vellum_selection)
                        set(_pulp_vellum_label "${_pulp_vellum_tag} (${_pulp_vellum_selection})")
                    endif()
                endif()
                _pulp_vellum_fetch("${_pulp_vellum_request}" "${_pulp_vellum_label}"
                    _pulp_vellum_tag _pulp_vellum_sdk)
                # Only an actual lookup restarts the day; fetching a remembered
                # tag again does not make the answer fresher.
                if(_pulp_vellum_lookup)
                    set(_PULP_VELLUM_LATEST_TAG "${_pulp_vellum_tag}" CACHE INTERNAL "")
                    string(TIMESTAMP _PULP_VELLUM_LATEST_AT_NOW "%s" UTC)
                    set(_PULP_VELLUM_LATEST_AT "${_PULP_VELLUM_LATEST_AT_NOW}" CACHE INTERNAL "")
                    set(PULP_VELLUM_REFRESH OFF CACHE BOOL
                        "Look PULP_VELLUM=latest up again on this configure instead of using the day-old answer (turns itself off)" FORCE)
                endif()
            endif()
            if(NOT _pulp_vellum_tag STREQUAL PULP_VELLUM_tag)
                message(WARNING
                    "Pulp: PULP_VELLUM=${_pulp_vellum_selection} selects Vellum ${_pulp_vellum_tag}; "
                    "this Pulp was tested with ${PULP_VELLUM_tag} (pulp.lock), so the pairing is untested")
            endif()
            _pulp_vellum_use("${_pulp_vellum_sdk}")
            _pulp_vellum_enable()
            message(STATUS "Pulp: Vellum ${_pulp_vellum_tag} (${_pulp_vellum_selection}) from ${_pulp_vellum_sdk}")
        endif()
    endif()
endmacro()
