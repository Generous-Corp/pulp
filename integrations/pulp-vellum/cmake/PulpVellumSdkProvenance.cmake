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
#   pulp_vellum_sdk_provenance(<source-sdk> <installed-root> <version> <lock-file> <out-json>)
#       Sets <out-json> to a pulp.vellum-sdk-provenance.v1 record. <source-sdk>
#       is the Vellum SDK the tree was built against and <installed-root> is
#       share/pulp/vellum-sdk/<version> in the install. The Vellum is recorded
#       as a release only when <source-sdk> sits in a staging written by
#       bundle_vellum_sdk.py (a 64-hex pulp-sdk-digest.txt and a
#       pulp.vellum-sdk-manifest.v2 pulp-sdk-manifest.txt beside it, under a
#       directory named <version>) and every file and symlink of
#       <installed-root> matches that manifest, which covers the whole release
#       archive (sdk/ and the CLI and tooling beside it), with nothing added
#       but the provenance record itself. It is the pinned release when that
#       digest is <lock-file>'s vellum.sdk_digest, its tag is v<version>, and the
#       manifest hashes to <lock-file>'s vellum.sdk_manifest_digest. The manifest
#       sits beside the tree it describes, so without that anchor a staging
#       edited together with its manifest would read as the pinned release; a
#       pinned archive whose manifest does not match the lock is recorded as
#       local. Anything else is recorded as local, unverified, with the reason.
include_guard(GLOBAL)

function(pulp_vellum_sdk_dedicated_root root out)
    set(${out} "" PARENT_SCOPE)
    if(NOT EXISTS "${root}/lib/cmake/Vellum/VellumConfig.cmake")
        set(${out} "no lib/cmake/Vellum/VellumConfig.cmake" PARENT_SCOPE)
        return()
    endif()
    # <directory>|<names allowed there besides vellum* and libvellum*>
    foreach(_rule "|bin;include;lib;mirror;share" "bin|" "include|" "lib|cmake;pkgconfig"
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
        elseif(_kind STREQUAL "file")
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

function(pulp_vellum_sdk_provenance source installed version lock_file out)
    get_filename_component(_source "${source}" ABSOLUTE)
    get_filename_component(_staging "${_source}/.." ABSOLUTE)
    get_filename_component(_staging_name "${_staging}" NAME)
    set(_lock_tag "")
    set(_lock_digest "")
    set(_lock_manifest "")
    if(EXISTS "${lock_file}")
        file(READ "${lock_file}" _lock)
        string(JSON _lock_tag ERROR_VARIABLE _ignored GET "${_lock}" vellum tag)
        string(JSON _lock_digest ERROR_VARIABLE _ignored GET "${_lock}" vellum sdk_digest)
        string(JSON _lock_manifest ERROR_VARIABLE _lock_manifest_error GET "${_lock}" vellum sdk_manifest_digest)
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
                if(_head MATCHES "^pulp\\.vellum-sdk-manifest\\.v1\t")
                    set(_reason "its manifest predates the whole-archive manifest; stage it again")
                elseif(NOT _head STREQUAL "pulp.vellum-sdk-manifest.v2\t${_digest}")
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
        string(REPLACE "\"" "'" _reason "${_reason}")
        string(JSON _json SET "${_json}" source "\"local\"")
        string(JSON _json SET "${_json}" vellum_sdk "\"${_source}\"")
        string(JSON _json SET "${_json}" verified "false")
        string(JSON _json SET "${_json}" reason "\"${_reason}\"")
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
