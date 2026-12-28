# Checks and records the Vellum SDK that an SDK installed from a tree built with
# PULP_UI_FROM_VELLUM_IN_TREE carries (PulpInstallRules.cmake). Runs at install
# time, from install(CODE), and from test_vellum_ui_in_tree.cmake's
# sdk-provenance scenario.
#
#   pulp_vellum_sdk_dedicated_root(<root> <out-reason>)
#       Sets <out-reason> empty when <root> holds a Vellum SDK and nothing else,
#       so copying it cannot carry a shared prefix (/opt/homebrew, /usr/local)
#       into the SDK; otherwise to the first entry that is not Vellum's.
#
#   pulp_vellum_sdk_provenance(<source-sdk> <installed-root> <version> <lock-file> <platform> <out-json>)
#       Sets <out-json> to a pulp.vellum-sdk-provenance.v1 record. <source-sdk>
#       is the Vellum SDK the tree was built against and <installed-root> is
#       share/pulp/vellum-sdk/<version> in the install. The Vellum is recorded
#       as a release only when <source-sdk> sits in a staging written by
#       bundle_vellum_sdk.py (a 64-hex pulp-sdk-digest.txt and a
#       pulp.vellum-sdk-manifest.v3 pulp-sdk-manifest.txt beside it, under a
#       directory named <version>) and every file and symlink of
#       <installed-root> matches that manifest, which covers the whole release
#       archive (sdk/ and the CLI and tooling beside it), with nothing added
#       but the provenance record itself, the owner-execute bit of every file
#       is the one the manifest records (`exec` or `file`), and the copy's
#       other permissions keep the policy in _pulp_vellum_sdk_mode_mismatch. It is the pinned release when that
#       digest is <lock-file>'s vellum.sdk_digest, its tag is v<version>, and the
#       manifest hashes to <lock-file>'s vellum.sdk_manifest_digest. The manifest
#       sits beside the tree it describes, so without that anchor a staging
#       edited together with its manifest would read as the pinned release; a
#       pinned archive whose manifest does not match the lock is recorded as
#       local. Anything else is recorded as local, unverified, with the reason.
include_guard(GLOBAL)
# A generated cmake_install.cmake sets no policies, and CMake 3 then has no
# IN_LIST and drops empty list elements.
cmake_policy(VERSION 3.24)

function(pulp_vellum_sdk_dedicated_root root out)
    set(${out} "" PARENT_SCOPE)
    if(NOT EXISTS "${root}/lib/cmake/Vellum/VellumConfig.cmake")
        set(${out} "no lib/cmake/Vellum/VellumConfig.cmake" PARENT_SCOPE)
        return()
    endif()
    # <directory>|<names allowed there besides vellum* and libvellum*>
    # On Windows, Skia reads icudtl.dat from beside the executable.
    foreach(_rule "|bin;include;lib;mirror;share" "bin|icudtl.dat" "include|" "lib|cmake;pkgconfig"
            "lib/cmake|" "lib/pkgconfig|" "share|doc" "share/doc|")
        string(REPLACE "|" ";" _fields "${_rule}")
        list(GET _fields 0 _dir)
        list(SUBLIST _fields 1 -1 _allowed)
        set(_path "${root}")
        if(_dir)
            set(_path "${root}/${_dir}")
        endif()
        if(NOT IS_DIRECTORY "${_path}")
            continue()
        endif()
        file(GLOB _entries RELATIVE "${_path}" LIST_DIRECTORIES true "${_path}/*")
        foreach(_entry IN LISTS _entries)
            string(TOLOWER "${_entry}" _lower)
            if(_entry IN_LIST _allowed OR _lower MATCHES "^(lib)?vellum")
                continue()
            endif()
            if(NOT _dir)
                set(${out} "it holds ${_entry}, which is not part of a Vellum SDK" PARENT_SCOPE)
            else()
                set(${out} "it holds ${_dir}/${_entry}, which is not part of a Vellum SDK" PARENT_SCOPE)
            endif()
            return()
        endforeach()
    endforeach()
endfunction()

# Sets `out` to the reason <installed> does not match the manifest text, or empty.
# The caller reads the manifest once and passes that text, so the lines checked
# here are exactly the bytes it hashed against the lock. Paths never hold `;`
# (bundle_vellum_sdk.py refuses them), so the text splits safely into a list.
function(_pulp_vellum_sdk_manifest_mismatch text installed out)
    string(REGEX REPLACE "\n$" "" _text "${text}")
    string(REPLACE "\n" ";" _lines "${_text}")
    list(POP_FRONT _lines)
    set(_expected "")
    file(REAL_PATH "${installed}" _real_root)
    foreach(_line IN LISTS _lines)
        string(REPLACE "\t" ";" _f "${_line}")
        list(LENGTH _f _n)
        if(NOT _n EQUAL 3)
            set(${out} "the manifest has a malformed line" PARENT_SCOPE)
            return()
        endif()
        list(GET _f 0 _kind)
        list(GET _f 1 _value)
        list(GET _f 2 _rel)
        # Every path stays inside the installed tree before anything opens it:
        # relative, no `.`/`..` segments, no backslash, and no directory on the
        # way that resolves outside the tree (a symlinked parent).
        if(_rel STREQUAL "" OR _rel MATCHES "^/" OR _rel MATCHES "(^|/)\\.\\.?(/|$)"
           OR _rel MATCHES "\\\\" OR _rel MATCHES "//")
            set(${out} "the manifest names a path outside the tree: '${_rel}'" PARENT_SCOPE)
            return()
        endif()
        set(_path "${installed}/${_rel}")
        get_filename_component(_parent "${_path}" DIRECTORY)
        if(EXISTS "${_parent}")
            file(REAL_PATH "${_parent}" _real_parent)
            string(FIND "${_real_parent}/" "${_real_root}/" _inside)
            if(NOT _inside EQUAL 0)
                set(${out} "${_rel} resolves outside the installed tree" PARENT_SCOPE)
                return()
            endif()
        endif()
        list(APPEND _expected "${_rel}")
        # What the manifest says about the file's owner-execute bit, kept for
        # the permission scan under a key that is safe for any path.
        if(_kind STREQUAL "exec" OR _kind STREQUAL "file")
            string(MD5 _key "${_rel}")
            set(_pulp_vellum_xbit_${_key} "${_kind}" PARENT_SCOPE)
        endif()
        if(_kind STREQUAL "link")
            if(NOT IS_SYMLINK "${_path}")
                set(${out} "${_rel} is not the symlink the manifest records" PARENT_SCOPE)
                return()
            endif()
            file(READ_SYMLINK "${_path}" _target)
            if(NOT _target STREQUAL _value)
                set(${out} "${_rel} links to ${_target}, not ${_value}" PARENT_SCOPE)
                return()
            endif()
        elseif(_kind STREQUAL "file" OR _kind STREQUAL "exec")
            if(IS_SYMLINK "${_path}" OR NOT EXISTS "${_path}" OR IS_DIRECTORY "${_path}")
                set(${out} "${_rel} is missing or not a regular file" PARENT_SCOPE)
                return()
            endif()
            file(SHA256 "${_path}" _digest)
            if(NOT _digest STREQUAL _value)
                set(${out} "${_rel} differs from the staged release" PARENT_SCOPE)
                return()
            endif()
        else()
            set(${out} "the manifest has an unknown entry kind '${_kind}'" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    file(GLOB_RECURSE _present RELATIVE "${installed}" LIST_DIRECTORIES false "${installed}/*")
    list(REMOVE_ITEM _present "pulp-vellum-provenance.json")
    foreach(_rel IN LISTS _present)
        if(NOT _rel IN_LIST _expected)
            set(${out} "${_rel} is not part of the staged release" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} "" PARENT_SCOPE)
endfunction()

# Reads the mode of every entry `find` selects under <root> (relative to it).
# Sets `out` to the entry count, or to "ERROR: <why>". Entry i (1-based) is
# reported in <out>_MODE_<i> as four octal digits (special, owner, group, other)
# and <out>_PATH_<i> as its path relative to <root>. Paths never enter a CMake
# list: a file name may hold ';', '[' or ']', any of which would merge or split
# records, so the listing is walked by position and every record is held in a
# variable of its own. `find -perm` cannot be used for the special bits: BSD
# find ignores setuid and setgid on a nosuid volume, while stat(1) reports
# them. Every selected entry must yield exactly one record, or the read fails.
function(_pulp_vellum_sdk_modes root out)
    set(${out} "ERROR: not read" PARENT_SCOPE)
    if(CMAKE_HOST_APPLE)
        set(_format -f "%Mp%Lp %N")
    else()
        set(_format -c "%a %n")
    endif()
    execute_process(COMMAND find . -mindepth 1 ${ARGN} -exec stat ${_format} {} +
        WORKING_DIRECTORY "${root}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _listing ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        set(${out} "ERROR: ${_err}" PARENT_SCOPE)
        return()
    endif()
    # One byte per selected entry, independent of any name.
    execute_process(COMMAND find . -mindepth 1 ${ARGN} -exec sh -c "for _ in \"\$@\"; do printf x; done" sh {} +
        WORKING_DIRECTORY "${root}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _tally ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        set(${out} "ERROR: ${_err}" PARENT_SCOPE)
        return()
    endif()
    string(LENGTH "${_tally}" _expected)
    set(_count 0)
    set(_rest "${_listing}")
    while(NOT _rest STREQUAL "")
        string(FIND "${_rest}" "\n" _eol)
        if(_eol LESS 0)
            set(_line "${_rest}")
            set(_rest "")
        else()
            string(SUBSTRING "${_rest}" 0 ${_eol} _line)
            math(EXPR _next "${_eol} + 1")
            string(SUBSTRING "${_rest}" ${_next} -1 _rest)
        endif()
        if(_line STREQUAL "")
            continue()
        endif()
        if(NOT _line MATCHES "^([0-7]+) \\./(.*)$")
            set(${out} "ERROR: unexpected stat line" PARENT_SCOPE)
            return()
        endif()
        set(_entry_mode "000${CMAKE_MATCH_1}")
        set(_entry_path "${CMAKE_MATCH_2}")
        string(LENGTH "${_entry_mode}" _length)
        math(EXPR _from "${_length} - 4")
        string(SUBSTRING "${_entry_mode}" ${_from} 4 _entry_mode)
        math(EXPR _count "${_count} + 1")
        set(${out}_MODE_${_count} "${_entry_mode}" PARENT_SCOPE)
        set(${out}_PATH_${_count} "${_entry_path}" PARENT_SCOPE)
    endwhile()
    if(NOT _count EQUAL _expected)
        set(${out} "ERROR: read ${_count} mode records for ${_expected} entries" PARENT_SCOPE)
        return()
    endif()
    set(${out} "${_count}" PARENT_SCOPE)
endfunction()

# Sets `out` to the reason the installed copy's permissions break the policy,
# or empty: no entry below the copy's root (which the install creates with the
# user's umask), other than a symlink, may be writable by group or others or
# carry a setuid, setgid or sticky bit, and each file's owner-execute bit must
# be the one the anchored manifest records. Staging extracts without those
# bits and the install creates directories 0755, so an honest copy passes.
# Windows files have none of these bits, so there is nothing to compare there;
# the manifest check of every file's content still holds.
function(_pulp_vellum_sdk_mode_mismatch installed out)
    set(${out} "" PARENT_SCOPE)
    if(CMAKE_HOST_WIN32)
        return()
    endif()
    _pulp_vellum_sdk_modes("${installed}" _modes ! -type l)
    if(_modes MATCHES "^ERROR: ")
        string(REGEX REPLACE "^ERROR: " "" _why "${_modes}")
        set(${out} "its permissions could not be read (${_why})" PARENT_SCOPE)
        return()
    endif()
    set(_i 1)
    while(_i LESS_EQUAL _modes)
        set(_mode "${_modes_MODE_${_i}}")
        set(_rel "${_modes_PATH_${_i}}")
        string(SUBSTRING "${_mode}" 0 1 _special)
        string(SUBSTRING "${_mode}" 2 1 _group)
        string(SUBSTRING "${_mode}" 3 1 _other)
        if(NOT _special STREQUAL "0" OR _group MATCHES "[2367]" OR _other MATCHES "[2367]")
            set(${out} "${_rel} has a mode the staged release never has (${_mode}: writable by others, or a special bit)" PARENT_SCOPE)
            return()
        endif()
        # The owner-execute bit of a file is the one the anchored manifest
        # records, in both directions: a tool that lost it and a header that
        # gained it are both not the pinned release.
        string(MD5 _key "${_rel}")
        if(DEFINED _pulp_vellum_xbit_${_key})
            string(SUBSTRING "${_mode}" 1 1 _owner)
            if(_pulp_vellum_xbit_${_key} STREQUAL "exec" AND NOT _owner MATCHES "[1357]")
                set(${out} "${_rel} is executable in the staged release but its owner-execute bit is missing (${_mode})" PARENT_SCOPE)
                return()
            endif()
            if(_pulp_vellum_xbit_${_key} STREQUAL "file" AND _owner MATCHES "[1357]")
                set(${out} "${_rel} is not executable in the staged release but has an owner-execute bit (${_mode})" PARENT_SCOPE)
                return()
            endif()
        endif()
        math(EXPR _i "${_i} + 1")
    endwhile()
endfunction()

# Sets `out` to <text> as a JSON string literal (quotes included): backslash,
# double quote and control characters escaped, so a path in a reason can
# neither break the record nor change what it reports.
function(_pulp_vellum_json_string text out)
    string(REPLACE "\\" "\\\\" _t "${text}")
    string(REPLACE "\"" "\\\"" _t "${_t}")
    string(REPLACE "\n" "\\n" _t "${_t}")
    string(REPLACE "\r" "\\r" _t "${_t}")
    string(REPLACE "\t" "\\t" _t "${_t}")
    # Every other control character (U+0000-U+001F) as \u00XX.
    foreach(_code RANGE 1 31)
        if(_code EQUAL 9 OR _code EQUAL 10 OR _code EQUAL 13)
            continue()
        endif()
        string(ASCII ${_code} _ch)
        string(FIND "${_t}" "${_ch}" _at)
        if(_at GREATER_EQUAL 0)
            string(HEX "${_ch}" _hex)
            string(REPLACE "${_ch}" "\\u00${_hex}" _t "${_t}")
        endif()
    endforeach()
    set(${out} "\"${_t}\"" PARENT_SCOPE)
endfunction()

function(pulp_vellum_sdk_provenance source installed version lock_file platform out)
    get_filename_component(_source "${source}" ABSOLUTE)
    get_filename_component(_staging "${_source}/.." ABSOLUTE)
    get_filename_component(_staging_name "${_staging}" NAME)
    set(_lock_tag "")
    set(_lock_digest "")
    set(_lock_manifest "")
    if(EXISTS "${lock_file}")
        file(READ "${lock_file}" _lock)
        string(JSON _lock_tag ERROR_VARIABLE _ignored GET "${_lock}" vellum tag)
        string(JSON _lock_digest ERROR_VARIABLE _ignored GET "${_lock}" vellum sdk "${platform}" digest)
        string(JSON _lock_manifest ERROR_VARIABLE _lock_manifest_error GET "${_lock}" vellum sdk "${platform}" manifest_digest)
        if(_lock_manifest_error)
            set(_lock_manifest "")
        endif()
    endif()

    set(_reason "")
    set(_marker "${_staging}/pulp-sdk-digest.txt")
    set(_manifest "${_staging}/pulp-sdk-manifest.txt")
    if(NOT EXISTS "${_marker}")
        set(_reason "not staged by bundle_vellum_sdk.py (no pulp-sdk-digest.txt beside it)")
    elseif(NOT _staging_name STREQUAL version)
        set(_reason "its staging directory is ${_staging_name}, not ${version}")
    else()
        file(READ "${_marker}" _digest)
        string(STRIP "${_digest}" _digest)
        if(NOT _digest MATCHES "^[0-9a-f]+$")
            set(_reason "its pulp-sdk-digest.txt is not a sha256 digest")
        else()
            string(LENGTH "${_digest}" _digest_length)
            if(NOT _digest_length EQUAL 64)
                set(_reason "its pulp-sdk-digest.txt is not a sha256 digest")
            elseif(NOT EXISTS "${_manifest}")
                set(_reason "no pulp-sdk-manifest.txt beside it, so the copy cannot be checked")
            else()
                # One read: the head, every line checked against the copy, and
                # the digest compared with the lock all come from this snapshot.
                file(READ "${_manifest}" _manifest_text)
                string(SHA256 _manifest_digest "${_manifest_text}")
                string(FIND "${_manifest_text}" "\n" _newline)
                string(SUBSTRING "${_manifest_text}" 0 ${_newline} _head)
                if(_head MATCHES "^pulp\\.vellum-sdk-manifest\\.v[12]\t")
                    set(_reason "its manifest predates the manifest that records executable modes; stage it again")
                elseif(NOT _head STREQUAL "pulp.vellum-sdk-manifest.v3\t${_digest}")
                    set(_reason "its manifest does not describe archive ${_digest}")
                elseif(_digest STREQUAL _lock_digest AND _lock_tag STREQUAL "v${version}"
                       AND NOT _lock_manifest MATCHES "^[0-9a-f]+$")
                    set(_reason "pulp.lock has no vellum.sdk_manifest_digest, so the staging manifest cannot be anchored")
                elseif(_digest STREQUAL _lock_digest AND _lock_tag STREQUAL "v${version}"
                       AND NOT _manifest_digest STREQUAL _lock_manifest)
                    # The anchor is checked before any path from the manifest is opened.
                    set(_reason "its staging manifest hashes to ${_manifest_digest}, not pulp.lock's vellum.sdk_manifest_digest ${_lock_manifest}")
                else()
                    _pulp_vellum_sdk_manifest_mismatch("${_manifest_text}" "${installed}" _reason)
                    if(_reason STREQUAL "")
                        _pulp_vellum_sdk_mode_mismatch("${installed}" _reason)
                    endif()
                endif()
            endif()
        endif()
    endif()

    set(_json "{}")
    string(JSON _json SET "${_json}" schema "\"pulp.vellum-sdk-provenance.v1\"")
    string(JSON _json SET "${_json}" version "\"${version}\"")
    if(_reason STREQUAL "")
        if(_digest STREQUAL _lock_digest AND _lock_tag STREQUAL "v${version}")
            set(_kind "pinned-release")
        else()
            set(_kind "release")
        endif()
        string(JSON _json SET "${_json}" source "\"${_kind}\"")
        string(JSON _json SET "${_json}" tag "\"v${version}\"")
        # The digest of the release archive; the SDK carries all of it, every
        # file of which matched the manifest staged from it.
        string(JSON _json SET "${_json}" archive_sha256 "\"${_digest}\"")
        string(JSON _json SET "${_json}" manifest_sha256 "\"${_manifest_digest}\"")
        string(JSON _json SET "${_json}" bundled "\".\"")
        string(JSON _json SET "${_json}" verified "true")
    else()
        _pulp_vellum_json_string("${_reason}" _reason_json)
        _pulp_vellum_json_string("${_source}" _source_json)
        string(JSON _json SET "${_json}" source "\"local\"")
        string(JSON _json SET "${_json}" vellum_sdk "${_source_json}")
        string(JSON _json SET "${_json}" verified "false")
        string(JSON _json SET "${_json}" reason "${_reason_json}")
    endif()
    if(_lock_tag)
        string(JSON _json SET "${_json}" lock_tag "\"${_lock_tag}\"")
        string(JSON _json SET "${_json}" lock_sdk_digest "\"${_lock_digest}\"")
        if(NOT _lock_manifest STREQUAL "")
            string(JSON _json SET "${_json}" lock_sdk_manifest_digest "\"${_lock_manifest}\"")
        endif()
    endif()
    set(${out} "${_json}" PARENT_SCOPE)
endfunction()
