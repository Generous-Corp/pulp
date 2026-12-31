# pulp_add_sparkle(): configure-time contract, checked without a network or a
# real Sparkle download (DIST_DIR points at a stub distribution, and nothing is
# built, so the stub framework is never linked).
#   * the Sparkle keys land in the app's Info.plist template, whether the
#     document-type helper ran before or after the call,
#   * a non-app target (a plug-in bundle) is refused,
#   * a private-key-shaped value or a plain-http feed is refused,
#   * automatic installation is off unless AUTOMATIC_INSTALL ON, and the
#     RELEASES_URL / INSTALLER facts the Settings note reads land in the
#     plist (a bad INSTALLER or a non-https RELEASES_URL is refused),
#   * profile metadata is explicit and unknown algorithms or incomplete profiles
#     are refused,
#   * with FETCHCONTENT_FULLY_DISCONNECTED ON and no pre-supplied distribution,
#     configure refuses instead of downloading; PULP_SPARKLE_DIST_DIR and a
#     hash-verified PULP_SPARKLE_ARCHIVE both satisfy it offline.
cmake_minimum_required(VERSION 3.24)

if(NOT CMAKE_HOST_APPLE)
    message(STATUS "SKIP: pulp_add_sparkle is macOS-only")
    return()
endif()

file(REMOVE_RECURSE "${FIXTURE_DIR}")
set(_dist "${FIXTURE_DIR}/dist")
file(MAKE_DIRECTORY "${_dist}/Sparkle.framework/Versions/B")
set(_key "mosCtB7H9gxWzbWUYyHiHTapl4sWMgkd4t09iIUnO2g=")

function(_fixture name body)
    set(_src "${FIXTURE_DIR}/${name}-src")
    file(MAKE_DIRECTORY "${_src}")
    file(WRITE "${_src}/main.cpp" "int main() { return 0; }\n")
    file(WRITE "${_src}/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.24)
project(SparkleFixture LANGUAGES CXX)
set(CMAKE_OSX_ARCHITECTURES arm64)
include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpDocumentTypes.cmake\")
include(\"${PULP_SOURCE_DIR}/tools/cmake/PulpSparkle.cmake\")
add_executable(App MACOSX_BUNDLE main.cpp)
add_library(Plug MODULE main.cpp)
set_target_properties(Plug PROPERTIES BUNDLE TRUE BUNDLE_EXTENSION vst3)
${body}
")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_src}" -B "${FIXTURE_DIR}/${name}"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(_rc "${_rc}" PARENT_SCOPE)
    set(_log "${_out}${_err}" PARENT_SCOPE)
endfunction()

function(_require_keys name)
    file(GLOB _templates "${FIXTURE_DIR}/${name}/PulpSparkle/App-Info.plist.in")
    if(NOT _templates)
        message(FATAL_ERROR "${name}: no derived Info.plist template")
    endif()
    file(READ "${_templates}" _t)
    foreach(_needle
            "<key>SUFeedURL</key>"
            "<string>https://example.com/releases/latest/download/appcast.xml</string>"
            "<key>SUPublicEDKey</key>" "<string>${_key}</string>"
            "<key>SUEnableAutomaticChecks</key>\n\t<false/>"
            "\${MACOSX_BUNDLE_BUNDLE_VERSION}")
        string(FIND "${_t}" "${_needle}" _at)
        if(_at EQUAL -1)
            message(FATAL_ERROR "${name}: template lacks ${_needle}:\n${_t}")
        endif()
    endforeach()
    # The keys sit inside the top-level dict, before it closes.
    string(FIND "${_t}" "<key>SUFeedURL</key>" _feed_at)
    string(FIND "${_t}" "</dict>" _close_at REVERSE)
    if(NOT _feed_at LESS _close_at)
        message(FATAL_ERROR "${name}: keys were written after </dict>")
    endif()
endfunction()

set(_call "pulp_add_sparkle(App FEED_URL \"https://example.com/releases/latest/download/appcast.xml\"
    PUBLIC_ED_KEY \"${_key}\" AUTOMATIC_CHECKS OFF DIST_DIR \"${_dist}\")")
set(_doc "pulp_declare_standalone_document_type(App UTI com.example.fixture.doc EXTENSION fxd
    DESCRIPTION \"Fixture\")")

_fixture(after_doc_types "${_doc}\n${_call}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "after_doc_types: configure failed:\n${_log}")
endif()
_require_keys(after_doc_types)

_fixture(before_doc_types "${_call}\n${_doc}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "before_doc_types: configure failed:\n${_log}")
endif()
_require_keys(before_doc_types)
file(READ "${FIXTURE_DIR}/before_doc_types/PulpSparkle/App-Info.plist.in" _t)
string(FIND "${_t}" "CFBundleDocumentTypes" _docs_at)
if(_docs_at EQUAL -1)
    message(FATAL_ERROR "before_doc_types: the document types were lost")
endif()

_fixture(profile_metadata
    "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    PROFILE_ID sparkle-ed25519-v1 KEY_ID fixture-key-2026 DIST_DIR \"${_dist}\")")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "profile_metadata: configure failed:\n${_log}")
endif()
file(READ "${FIXTURE_DIR}/profile_metadata/PulpSparkle/App-Info.plist.in" _profile_t)
foreach(_needle
        "<key>PulpSparkleProfile</key>\n\t<string>sparkle-ed25519-v1</string>"
        "<key>PulpSparkleAlgorithm</key>\n\t<string>ed25519</string>"
        "<key>PulpSparkleKeyID</key>\n\t<string>fixture-key-2026</string>")
    string(FIND "${_profile_t}" "${_needle}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "profile_metadata: template lacks ${_needle}:\n${_profile_t}")
    endif()
endforeach()

_fixture(profile_missing_key
    "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    PROFILE_ID sparkle-ed25519-v1 DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "PROFILE_ID and KEY_ID must be supplied together")
    message(FATAL_ERROR "profile_missing_key: incomplete profile was accepted:\n${_log}")
endif()

_fixture(profile_unknown_algorithm
    "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    PROFILE_ID sparkle-future-v1 KEY_ID fixture-key-2026 ALGORITHM ml-dsa-65 DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "unsupported ALGORITHM")
    message(FATAL_ERROR "profile_unknown_algorithm: unknown algorithm was accepted:\n${_log}")
endif()

# What CMake actually generated into the bundle parses and carries the keys.
foreach(_name after_doc_types before_doc_types)
    set(_plist "${FIXTURE_DIR}/${_name}/App.app/Contents/Info.plist")
    execute_process(COMMAND plutil -extract SUPublicEDKey raw "${_plist}"
        RESULT_VARIABLE _prc OUTPUT_VARIABLE _got OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _prc EQUAL 0 OR NOT _got STREQUAL _key)
        message(FATAL_ERROR "${_name}: generated Info.plist lacks SUPublicEDKey (${_got})")
    endif()
endforeach()

# Defaults: no update facts declared, automatic installation off.
file(READ "${FIXTURE_DIR}/after_doc_types/PulpSparkle/App-Info.plist.in" _t)
foreach(_absent "PulpUpdatesReleasesURL" "PulpUpdatesInstaller")
    string(FIND "${_t}" "${_absent}" _at)
    if(NOT _at EQUAL -1)
        message(FATAL_ERROR "defaults: ${_absent} written without being declared:\n${_t}")
    endif()
endforeach()
string(FIND "${_t}" "<key>SUAllowsAutomaticUpdates</key>\n\t<false/>" _at)
if(_at EQUAL -1)
    message(FATAL_ERROR "defaults: automatic installation is not off by default:\n${_t}")
endif()

_fixture(update_facts "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    RELEASES_URL \"https://github.com/me/app/releases\" INSTALLER package
    AUTOMATIC_INSTALL ON DIST_DIR \"${_dist}\")")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "update_facts: configure failed:\n${_log}")
endif()
set(_plist "${FIXTURE_DIR}/update_facts/App.app/Contents/Info.plist")
foreach(_pair "PulpUpdatesReleasesURL=https://github.com/me/app/releases"
              "PulpUpdatesInstaller=package" "SUAllowsAutomaticUpdates=true")
    string(REPLACE "=" ";" _kv "${_pair}")
    list(GET _kv 0 _k)
    list(GET _kv 1 _want)
    execute_process(COMMAND plutil -extract "${_k}" raw "${_plist}"
        RESULT_VARIABLE _prc OUTPUT_VARIABLE _got OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _prc EQUAL 0 OR NOT _got STREQUAL _want)
        message(FATAL_ERROR "update_facts: ${_k} is '${_got}', want '${_want}'")
    endif()
endforeach()

_fixture(installer_refused "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    INSTALLER dmg DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "INSTALLER must be package or app")
    message(FATAL_ERROR "installer_refused: an unknown INSTALLER was accepted:\n${_log}")
endif()

_fixture(releases_http_refused "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    RELEASES_URL \"http://e.com/releases\" DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "RELEASES_URL must be an https")
    message(FATAL_ERROR "releases_http_refused: a plain-http RELEASES_URL was accepted:\n${_log}")
endif()

_fixture(plugin_refused
    "pulp_add_sparkle(Plug FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\" DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "never in an AU/VST3/CLAP plug-in bundle")
    message(FATAL_ERROR "plugin_refused: a plug-in bundle was accepted:\n${_log}")
endif()

_fixture(private_key_refused
    "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"not-a-public-key\" DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "PUBLIC_ED_KEY must be")
    message(FATAL_ERROR "private_key_refused: a malformed key was accepted:\n${_log}")
endif()

_fixture(http_refused
    "pulp_add_sparkle(App FEED_URL \"http://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\" DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "FEED_URL must be https")
    message(FATAL_ERROR "http_refused: a plain-http feed was accepted:\n${_log}")
endif()

_fixture(file_refused
    "pulp_add_sparkle(App FEED_URL \"file:///tmp/appcast.xml\" PUBLIC_ED_KEY \"${_key}\" DIST_DIR \"${_dist}\")")
if(_rc EQUAL 0 OR NOT _log MATCHES "Sparkle refuses file://")
    message(FATAL_ERROR "file_refused: a file:// feed was accepted:\n${_log}")
endif()

_fixture(loopback_http_ok
    "pulp_add_sparkle(App FEED_URL \"http://127.0.0.1:8765/appcast.xml\" PUBLIC_ED_KEY \"${_key}\" DIST_DIR \"${_dist}\")")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "loopback_http_ok: a loopback practice feed was refused:\n${_log}")
endif()

set(_offline_call "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\")")

_fixture(disconnected_refused "set(FETCHCONTENT_FULLY_DISCONNECTED ON)\n${_offline_call}")
if(_rc EQUAL 0 OR NOT _log MATCHES "FETCHCONTENT_FULLY_DISCONNECTED is ON, so Sparkle")
    message(FATAL_ERROR "disconnected_refused: a disconnected configure was not refused:\n${_log}")
endif()
file(GLOB _fetched "${FIXTURE_DIR}/disconnected_refused/_deps/sparkle-*/*.tar.xz")
if(_fetched)
    message(FATAL_ERROR "disconnected_refused: an archive appeared: ${_fetched}")
endif()

_fixture(disconnected_dist_dir_ok
    "set(FETCHCONTENT_FULLY_DISCONNECTED ON)\nset(PULP_SPARKLE_DIST_DIR \"${_dist}\")\n${_offline_call}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "disconnected_dist_dir_ok: PULP_SPARKLE_DIST_DIR was not used:\n${_log}")
endif()

set(_archive "${FIXTURE_DIR}/Sparkle-9.9.9.tar.xz")
execute_process(COMMAND "${CMAKE_COMMAND}" -E tar cJf "${_archive}" Sparkle.framework
    WORKING_DIRECTORY "${_dist}" RESULT_VARIABLE _tar_rc)
if(NOT _tar_rc EQUAL 0)
    message(FATAL_ERROR "could not build the stub archive")
endif()
file(SHA256 "${_archive}" _archive_sha)
set(_archive_call "pulp_add_sparkle(App FEED_URL \"https://e.com/a.xml\" PUBLIC_ED_KEY \"${_key}\"
    VERSION 9.9.9 SHA256 SHA_PLACEHOLDER)")

string(REPLACE SHA_PLACEHOLDER "${_archive_sha}" _call_ok "${_archive_call}")
_fixture(disconnected_archive_ok
    "set(FETCHCONTENT_FULLY_DISCONNECTED ON)\nset(PULP_SPARKLE_ARCHIVE \"${_archive}\")\n${_call_ok}")
if(NOT _rc EQUAL 0 OR NOT EXISTS
        "${FIXTURE_DIR}/disconnected_archive_ok/_deps/sparkle-9.9.9/dist/Sparkle.framework")
    message(FATAL_ERROR "disconnected_archive_ok: PULP_SPARKLE_ARCHIVE was not extracted:\n${_log}")
endif()

string(REPLACE SHA_PLACEHOLDER "0000000000000000000000000000000000000000000000000000000000000000"
    _call_bad "${_archive_call}")
_fixture(archive_hash_refused
    "set(FETCHCONTENT_FULLY_DISCONNECTED ON)\nset(PULP_SPARKLE_ARCHIVE \"${_archive}\")\n${_call_bad}")
if(_rc EQUAL 0 OR NOT _log MATCHES "does not match the pinned")
    message(FATAL_ERROR "archive_hash_refused: an unverified archive was accepted:\n${_log}")
endif()

message(STATUS "pulp_add_sparkle configure contract: OK")
