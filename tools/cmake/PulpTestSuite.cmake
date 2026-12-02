# PulpTestSuite.cmake — shared helper for declaring Catch2 unit-test binaries.
#
# Keeps test/CMakeLists.txt from owning thousands of repeated target lines. The
# common 3-line pattern
#
#     add_executable(pulp-test-X test_X.cpp)
#     target_link_libraries(pulp-test-X PRIVATE pulp::Y Catch2::Catch2WithMain)
#     catch_discover_tests(pulp-test-X)
#
# collapses to a single
#
#     pulp_add_test_suite(pulp-test-X LIBRARIES pulp::Y)
#
# saving 2 lines per migrated test plus consolidating the
# catch_discover_tests() wiring in one place so future Catch2-config
# changes only need to touch this helper.
#
# Validation goal: normalized `ctest -N -V` output stays identical for every
# migrated test. The helper always uses the
# `pulp-test-<name>` convention and always links Catch2WithMain, so
# discovered test names and properties are preserved byte-for-byte
# unless an EXTRA_PROPERTIES override is passed in.

include_guard(GLOBAL)

include(${CMAKE_CURRENT_LIST_DIR}/PulpTestTimeout.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/PulpTestSharedObjects.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/PulpTestData.cmake)

# ---------------------------------------------------------------------------
# Shared precompiled header for Catch2 suites
#
# Every Catch2 test TU re-parses the Catch2 macros plus the same dozen
# standard-library headers; across the ~1,200 suites that parse dominates the
# test tree's compile cost. Two carrier targets, `pulp-test-pch-cxx20` and
# `pulp-test-pch-cxx23`, each precompile that common prefix once, and every
# eligible Catch2 executable reuses the carrier that matches its effective
# C++ standard via PRECOMPILE_HEADERS_REUSE_FROM. Two carriers exist because
# pulp-format-core publishes cxx_std_23 and clang refuses to load a PCH built
# for a different -std.
#
# Eligibility is decided once per directory, after every manifest in it has
# run, so post-declaration edits (target_sources adding a .mm, a
# target_compile_options(-fno-exceptions)) are seen. A target is skipped, and
# the reason recorded, when reusing the PCH could change what it compiles:
#   * a non-C++ source (ObjC++ .mm / C) — CMake refuses a CXX-only carrier
#     for an OBJCXX TU, and a C TU never shares the header set;
#   * a per-target or per-source -f / -std / -O / -x / -m / -U option — clang
#     rejects a PCH across exceptions / RTTI / standard mismatches, so these
#     fail loudly, but they are excluded up front rather than relying on the
#     error;
#   * a per-target or per-source definition that reconfigures a header the
#     PCH already parsed (_LIBCPP_* / _GLIBCXX_* / CATCH_* / NOMINMAX / ...) —
#     clang accepts a consumer macro the PCH never saw *silently*, which is
#     the one mismatch that changes semantics without an error;
#   * an explicit CXX_STANDARD / CXX_EXTENSIONS other than the carrier's;
#   * a POSITION_INDEPENDENT_CODE other than the tree's (the carrier compiles
#     with the executable PIE option, and Linux clang rejects a PIE mismatch);
#   * NO_PCH on the pulp_add_test_suite or pulp_add_test_group call (or
#     PULP_TEST_NO_PCH on a raw add_executable target). A group is one compile
#     line, so its members cannot opt out one at a time.
# Extra consumer-only definitions (the -D<fixture path> most suites carry) are
# fine: clang honors them for the TU and the PCH'd headers do not read them.
# That holds per source too, which is where a group member's
# COMPILE_DEFINITIONS / INCLUDE_DIRS land, so a group keeps the PCH.
#
# The decisions are written to <build>/pulp-test-pch.tsv; the `test-pch-wiring`
# ctest cross-checks that ledger against the generated compile lines.
#
# PULP_TEST_PCH=OFF disables the whole mechanism (every suite compiles exactly
# as before). It defaults ON only for Clang, where it is measured; GCC PCH is
# silently ignored on any flag mismatch and MSVC needs the carrier object
# linked, neither of which this wiring has been validated against.
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set(_pulp_test_pch_default ON)
else()
    set(_pulp_test_pch_default OFF)
endif()
option(PULP_TEST_PCH
    "Share one precompiled Catch2 + standard-library header across Catch2 test executables (Clang only)"
    ${_pulp_test_pch_default})

# Headers precompiled into each carrier. Only Catch2 and the standard library:
# a Pulp header here would tie every suite's rebuild to it.
set(PULP_TEST_PCH_HEADERS
    <catch2/catch_test_macros.hpp>
    <catch2/catch_approx.hpp>
    <catch2/matchers/catch_matchers_floating_point.hpp>
    <catch2/matchers/catch_matchers_string.hpp>
    <algorithm> <array> <atomic> <chrono> <cmath> <cstddef> <cstdint> <cstdio>
    <cstdlib> <cstring> <filesystem> <fstream> <functional> <limits> <memory>
    <numbers> <optional> <span> <sstream> <string> <string_view> <thread>
    <type_traits> <utility> <vector>
    CACHE STRING "Headers precompiled into the shared Catch2 test PCH")
mark_as_advanced(PULP_TEST_PCH_HEADERS)

# Per-target definitions that reconfigure a header the PCH has already parsed.
set(_PULP_TEST_PCH_SENSITIVE_DEFINE_REGEX
    "^-?D?(_LIBCPP_|_GLIBCXX_|CATCH_|_CRT_|NOMINMAX|_USE_MATH_DEFINES|__STDC_)")

# Directory that owns the carrier targets. Pinning it keeps the carriers'
# inherited directory flags stable whatever order the tree's directories are
# processed in; a suite declared elsewhere (an example's test) reuses them only
# if it is processed after this directory and its directory flags match.
set(PULP_TEST_PCH_CARRIER_DIR "${CMAKE_SOURCE_DIR}/test" CACHE PATH
    "Source directory whose scope creates the shared Catch2 test PCH carriers")
mark_as_advanced(PULP_TEST_PCH_CARRIER_DIR)

# Returns (in ${out}) the carrier target for C++ standard ${std}, creating it
# on first use inside PULP_TEST_PCH_CARRIER_DIR, or "" when called from another
# directory before the carrier exists. The carrier is a static library with
# one stub TU; consumers never link it, they only reuse its PCH.
function(_pulp_test_pch_carrier out std)
    set(_carrier "pulp-test-pch-cxx${std}")
    if(NOT TARGET ${_carrier})
        if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL PULP_TEST_PCH_CARRIER_DIR)
            set(${out} "" PARENT_SCOPE)
            return()
        endif()
        set(_stub "${CMAKE_BINARY_DIR}/pulp-test-pch/cxx${std}_stub.cpp")
        if(NOT EXISTS "${_stub}")
            file(WRITE "${_stub}"
                "// Stub translation unit: it exists so CMake has a compile\n"
                "// step to attach the shared Catch2 test PCH to.\n"
                "namespace pulp::test_pch { int carrier_cxx${std}() { return ${std}; } }\n")
        endif()
        add_library(${_carrier} STATIC EXCLUDE_FROM_ALL "${_stub}")
        # Targets inherit the directory's COMPILE_OPTIONS / COMPILE_DEFINITIONS
        # at creation. Remember what this carrier inherited so a consumer
        # created under different directory flags is refused, not mismatched.
        get_property(_dir_opts DIRECTORY PROPERTY COMPILE_OPTIONS)
        get_property(_dir_defs DIRECTORY PROPERTY COMPILE_DEFINITIONS)
        set_target_properties(${_carrier} PROPERTIES
            CXX_STANDARD ${std}
            CXX_STANDARD_REQUIRED ON
            FOLDER "test-pch"
            PULP_TEST_PCH_DIRECTORY_OPTIONS "${_dir_opts}"
            PULP_TEST_PCH_DIRECTORY_DEFINITIONS "${_dir_defs}")
        # Include dirs only: linking Catch2 would pull its usage requirements
        # (definitions, features) into the carrier, and any definition the
        # PCH is built with but a consumer lacks is accepted by clang without
        # a diagnostic. The carrier must carry no definition of its own.
        target_include_directories(${_carrier} PRIVATE
            $<TARGET_PROPERTY:Catch2::Catch2,INTERFACE_INCLUDE_DIRECTORIES>)
        # Consumers are executables, which compile with the PIE option under
        # POSITION_INDEPENDENT_CODE, while a static library gets the PIC one.
        # Linux clang refuses a PCH whose PIE setting differs ("is pie differs
        # in PCH file vs. current file"); Apple clang accepts it, so a mismatch
        # only fails off macOS. Compile the carrier as an executable would.
        set_target_properties(${_carrier} PROPERTIES POSITION_INDEPENDENT_CODE OFF)
        if(CMAKE_POSITION_INDEPENDENT_CODE AND CMAKE_CXX_COMPILE_OPTIONS_PIE)
            target_compile_options(${_carrier} PRIVATE ${CMAKE_CXX_COMPILE_OPTIONS_PIE})
            set_target_properties(${_carrier} PROPERTIES PULP_TEST_PCH_PIE ON)
        else()
            set_target_properties(${_carrier} PROPERTIES PULP_TEST_PCH_PIE OFF)
        endif()
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # Without this clang stamps the build time into the .pch, so a
            # regenerated PCH differs byte-for-byte and every consumer misses
            # in ccache. With it, the same inputs produce the same .pch.
            target_compile_options(${_carrier} PRIVATE -Xclang -fno-pch-timestamp)
        endif()
        # The .pch embeds this build tree's absolute paths; never let ccache
        # serve it to another tree (see Ccache.cmake).
        if(COMMAND pulp_ccache_key_on_build_path)
            pulp_ccache_key_on_build_path(${_carrier})
        endif()
        set(_headers "")
        foreach(_h IN LISTS PULP_TEST_PCH_HEADERS)
            list(APPEND _headers "$<$<COMPILE_LANGUAGE:CXX>:${_h}>")
        endforeach()
        target_precompile_headers(${_carrier} PRIVATE ${_headers})
    endif()
    set(${out} "${_carrier}" PARENT_SCOPE)
endfunction()

# Effective C++ standard of an executable, resolved the way CMake will at
# generate time: its CXX_STANDARD property (every target gets one from
# CMAKE_CXX_STANDARD at creation; pulp-format sets 23 explicitly) raised by the
# largest cxx_std_N compile feature reachable through the target's own
# COMPILE_FEATURES and the INTERFACE_COMPILE_FEATURES of its transitive,
# non-LINK_ONLY link interface. The same walk reports, in ${out}_sensitive_define,
# the first INTERFACE_COMPILE_DEFINITIONS entry that would reconfigure a
# header the PCH already parsed (empty when there is none).
function(_pulp_test_pch_effective_std out target)
    set(_sensitive "")
    get_target_property(_std ${target} CXX_STANDARD)
    if(NOT _std)
        set(_std "${CMAKE_CXX_STANDARD}")
    endif()
    if(NOT _std)
        set(_std 0)
    endif()
    set(_queue "${target}")
    set(_seen "")
    list(LENGTH _queue _pending)
    while(_pending GREATER 0)
        list(POP_FRONT _queue _t)
        list(LENGTH _queue _pending)
        if(NOT TARGET "${_t}")
            continue()
        endif()
        get_target_property(_aliased "${_t}" ALIASED_TARGET)
        if(_aliased)
            set(_t "${_aliased}")
        endif()
        if("${_t}" IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_t}")
        get_target_property(_type "${_t}" TYPE)
        set(_features "")
        set(_links "")
        if("${_t}" STREQUAL "${target}")
            get_target_property(_features "${_t}" COMPILE_FEATURES)
            get_target_property(_links "${_t}" LINK_LIBRARIES)
        endif()
        get_target_property(_ifeatures "${_t}" INTERFACE_COMPILE_FEATURES)
        get_target_property(_ilinks "${_t}" INTERFACE_LINK_LIBRARIES)
        get_target_property(_idefs "${_t}" INTERFACE_COMPILE_DEFINITIONS)
        foreach(_v IN ITEMS _features _links _ifeatures _ilinks _idefs)
            if(NOT ${_v})
                set(${_v} "")  # unset properties read back as <var>-NOTFOUND
            endif()
        endforeach()
        foreach(_d IN LISTS _idefs)
            if(NOT _sensitive AND _d MATCHES "${_PULP_TEST_PCH_SENSITIVE_DEFINE_REGEX}")
                set(_sensitive "${_t}:${_d}")
            endif()
        endforeach()
        foreach(_f IN LISTS _features _ifeatures)
            if(_f MATCHES "^cxx_std_([0-9]+)$" AND CMAKE_MATCH_1 GREATER _std)
                set(_std "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        foreach(_l IN LISTS _links _ilinks)
            if(_l MATCHES "^\\$<LINK_ONLY:")
                continue()  # private deps of a dependency carry no compile features
            endif()
            if(_l MATCHES "^\\$<BUILD_INTERFACE:(.*)>$")
                set(_l "${CMAKE_MATCH_1}")
            endif()
            if(_l MATCHES "\\$<")
                continue()
            endif()
            list(APPEND _queue "${_l}")
        endforeach()
        list(LENGTH _queue _pending)
    endwhile()
    set(${out} "${_std}" PARENT_SCOPE)
    set(${out}_sensitive_define "${_sensitive}" PARENT_SCOPE)
endfunction()

# Classifies one executable: sets ${out} to "pch <carrier>" or "skip <reason>".
function(_pulp_test_pch_classify out target)
    get_target_property(_no_pch ${target} PULP_TEST_NO_PCH)
    if(_no_pch)
        set(${out} "skip\tno-pch-requested" PARENT_SCOPE)
        return()
    endif()
    get_target_property(_sources ${target} SOURCES)
    foreach(_s IN LISTS _sources)
        if(_s MATCHES "^\\$<TARGET_OBJECTS:[^>]+>$"
                OR _s MATCHES "^\\$<\\$<.*>:\\$<TARGET_OBJECTS:[^>]+>>$")
            continue()  # already-compiled objects, not a TU of this target
        endif()
        if(_s MATCHES "^\\$<\\$<.*>:([^<>]+)>$")
            # A conditionally listed source ($<$<BOOL:...>:path>): either
            # absent or compiled as the path says, so judge the path.
            set(_s "${CMAKE_MATCH_1}")
        endif()
        if(_s MATCHES "\\$<")
            set(${out} "skip\tgenex-source:${_s}" PARENT_SCOPE)
            return()
        endif()
        get_source_file_property(_lang "${_s}" TARGET_DIRECTORY ${target} LANGUAGE)
        if(_lang AND NOT _lang STREQUAL "CXX")
            set(${out} "skip\tsource-language:${_lang}" PARENT_SCOPE)
            return()
        endif()
        if(_s MATCHES "\\.(mm|m|M)$")
            set(${out} "skip\tobjcxx-source" PARENT_SCOPE)
            return()
        endif()
        if(NOT _s MATCHES "\\.(cpp|cc|cxx|hpp|h|hh|hxx|inl|ipp)$")
            set(${out} "skip\tnon-cxx-source:${_s}" PARENT_SCOPE)
            return()
        endif()
        get_source_file_property(_sopts "${_s}" TARGET_DIRECTORY ${target} COMPILE_OPTIONS)
        get_source_file_property(_sflags "${_s}" TARGET_DIRECTORY ${target} COMPILE_FLAGS)
        if(_sopts OR _sflags)
            set(${out} "skip\tper-source-flags:${_s}" PARENT_SCOPE)
            return()
        endif()
        # A group member's COMPILE_DEFINITIONS / INCLUDE_DIRS live on its
        # sources. They are as PCH-compatible per source as per target, with
        # the same one exception: a definition that reconfigures a header
        # the PCH already parsed.
        get_source_file_property(_sdefs "${_s}" TARGET_DIRECTORY ${target} COMPILE_DEFINITIONS)
        if(_sdefs)
            foreach(_d IN LISTS _sdefs)
                if(_d MATCHES "${_PULP_TEST_PCH_SENSITIVE_DEFINE_REGEX}")
                    set(${out} "skip\tper-source-definition:${_d}" PARENT_SCOPE)
                    return()
                endif()
            endforeach()
        endif()
    endforeach()
    get_target_property(_flags ${target} COMPILE_FLAGS)
    if(_flags)
        set(${out} "skip\tcompile-flags" PARENT_SCOPE)
        return()
    endif()
    # Only the target's OWN options and definitions matter: its directory's
    # are inherited by carrier and consumer alike (compared below).
    get_target_property(_src_dir ${target} SOURCE_DIR)
    get_property(_dir_opts DIRECTORY "${_src_dir}" PROPERTY COMPILE_OPTIONS)
    get_property(_dir_defs DIRECTORY "${_src_dir}" PROPERTY COMPILE_DEFINITIONS)
    get_target_property(_opts ${target} COMPILE_OPTIONS)
    if(_opts AND _dir_opts)
        list(REMOVE_ITEM _opts ${_dir_opts})
    endif()
    foreach(_o IN LISTS _opts)
        if(_o MATCHES "\\$<")
            set(${out} "skip\tgenex-compile-option:${_o}" PARENT_SCOPE)
            return()
        endif()
        if(_o MATCHES "^-(f|std=|O|X|x|m|U|nostd|stdlib|include|isystem)"
                OR _o MATCHES "^/(EH|GR|std:|O)")
            set(${out} "skip\tcompile-option:${_o}" PARENT_SCOPE)
            return()
        endif()
        if(_o MATCHES "${_PULP_TEST_PCH_SENSITIVE_DEFINE_REGEX}")
            set(${out} "skip\tcompile-option:${_o}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    get_target_property(_defs ${target} COMPILE_DEFINITIONS)
    if(_defs AND _dir_defs)
        list(REMOVE_ITEM _defs ${_dir_defs})
    endif()
    foreach(_d IN LISTS _defs)
        if(_d MATCHES "${_PULP_TEST_PCH_SENSITIVE_DEFINE_REGEX}")
            set(${out} "skip\tcompile-definition:${_d}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    _pulp_test_pch_effective_std(_std ${target})
    if(_std_sensitive_define)
        set(${out} "skip\tinterface-definition:${_std_sensitive_define}" PARENT_SCOPE)
        return()
    endif()
    if(NOT _std MATCHES "^(20|23)$")
        set(${out} "skip\tcxx-standard:${_std}" PARENT_SCOPE)
        return()
    endif()
    _pulp_test_pch_carrier(_carrier ${_std})
    if(NOT _carrier)
        set(${out} "skip\tcarrier-not-in-scope:cxx${_std}" PARENT_SCOPE)
        return()
    endif()
    get_target_property(_ext ${target} CXX_EXTENSIONS)
    get_target_property(_carrier_ext ${_carrier} CXX_EXTENSIONS)
    foreach(_v IN ITEMS _ext _carrier_ext)
        if(${_v} MATCHES "-NOTFOUND$")
            set(${_v} "")  # unset reads back as <var>-NOTFOUND, which embeds the variable name
        endif()
    endforeach()
    if(NOT "${_ext}" STREQUAL "${_carrier_ext}")
        set(${out} "skip\tcxx-extensions:${_ext}" PARENT_SCOPE)
        return()
    endif()
    # The carrier compiles as a position-independent executable when the tree
    # sets CMAKE_POSITION_INDEPENDENT_CODE; a consumer that overrides that has
    # a different PIE setting, which Linux clang rejects.
    get_target_property(_pic ${target} POSITION_INDEPENDENT_CODE)
    get_target_property(_carrier_pie ${_carrier} PULP_TEST_PCH_PIE)
    if((_pic AND NOT _carrier_pie) OR (NOT _pic AND _carrier_pie))
        set(${out} "skip\tposition-independent-code:${_pic}" PARENT_SCOPE)
        return()
    endif()
    get_target_property(_carrier_dir_opts ${_carrier} PULP_TEST_PCH_DIRECTORY_OPTIONS)
    get_target_property(_carrier_dir_defs ${_carrier} PULP_TEST_PCH_DIRECTORY_DEFINITIONS)
    if(NOT "${_dir_opts}" STREQUAL "${_carrier_dir_opts}"
            OR NOT "${_dir_defs}" STREQUAL "${_carrier_dir_defs}")
        set(${out} "skip\tdirectory-flags-differ-from-carrier" PARENT_SCOPE)
        return()
    endif()
    set(${out} "pch\t${_carrier}" PARENT_SCOPE)
endfunction()

# Classifies every Catch2 executable declared directly in ${dir} (once: a
# target already in the ledger is left alone), applying the PCH to the
# eligible ones.
function(_pulp_test_pch_process_directory dir)
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(_done GLOBAL PROPERTY PULP_TEST_PCH_HANDLED)
    foreach(_t IN LISTS _targets)
        if("${_t}" IN_LIST _done)
            continue()
        endif()
        get_target_property(_type ${_t} TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            continue()
        endif()
        get_target_property(_links ${_t} LINK_LIBRARIES)
        if(NOT ("Catch2::Catch2WithMain" IN_LIST _links OR "Catch2::Catch2" IN_LIST _links))
            continue()
        endif()
        if(PULP_TEST_PCH)
            _pulp_test_pch_classify(_verdict ${_t})
        else()
            set(_verdict "off\tPULP_TEST_PCH=OFF")
        endif()
        if(_verdict MATCHES "^pch\t(.+)$")
            target_precompile_headers(${_t} REUSE_FROM ${CMAKE_MATCH_1})
        endif()
        set_property(GLOBAL APPEND PROPERTY PULP_TEST_PCH_HANDLED "${_t}")
        set_property(GLOBAL APPEND PROPERTY PULP_TEST_PCH_LEDGER "${_t}\t${_verdict}")
    endforeach()
endfunction()

# Apple's linker orders ObjC selector stubs (__TEXT,__objc_stubs) differently
# from one link of identical objects to the next once a binary carries enough
# of them (SDL3 alone brings about a thousand), so two builds of one tree
# produce test executables that differ only there. The "small" stub form is
# laid out deterministically. Applied to every executable and loadable module
# under test/, so a test binary's bytes depend only on its inputs; shipped
# products are linked unchanged. test_link_determinism.py relinks a real test
# executable and fails on more than one hash.
set(PULP_TEST_DETERMINISTIC_LINK_OPTIONS "")
if(APPLE)
    include(CheckLinkerFlag)
    check_linker_flag(CXX "-Wl,-objc_stubs_small" PULP_LINKER_HAS_OBJC_STUBS_SMALL)
    if(PULP_LINKER_HAS_OBJC_STUBS_SMALL)
        set(PULP_TEST_DETERMINISTIC_LINK_OPTIONS "-Wl,-objc_stubs_small")
    endif()
    execute_process(COMMAND ${CMAKE_LINKER} -v ERROR_VARIABLE _pulp_ld_version OUTPUT_VARIABLE _pulp_ld_out
                    ERROR_STRIP_TRAILING_WHITESPACE)
    string(REGEX MATCH "PROJECT:[^\n ]+" _pulp_ld_version "${_pulp_ld_version}${_pulp_ld_out}")
    set_property(GLOBAL PROPERTY PULP_TEST_DETERMINISTIC_LINK_OPTIONS "${PULP_TEST_DETERMINISTIC_LINK_OPTIONS}")
    file(WRITE "${CMAKE_BINARY_DIR}/pulp-test-link-determinism.txt"
        "options=${PULP_TEST_DETERMINISTIC_LINK_OPTIONS}\nlinker=${_pulp_ld_version}\n")
endif()

# For a test executable created outside the test directories' finalize pass
# (a deferred call in the top-level directory).
function(pulp_test_deterministic_link target)
    get_property(_opts GLOBAL PROPERTY PULP_TEST_DETERMINISTIC_LINK_OPTIONS)
    if(_opts)
        target_link_options(${target} PRIVATE ${_opts})
    endif()
endfunction()

# Adds the deterministic-link options to every executable and module declared
# directly in ${dir} (once per target).
function(_pulp_test_link_process_directory dir)
    if(NOT PULP_TEST_DETERMINISTIC_LINK_OPTIONS)
        return()
    endif()
    get_property(_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(_done GLOBAL PROPERTY PULP_TEST_LINK_HANDLED)
    foreach(_t IN LISTS _targets)
        if("${_t}" IN_LIST _done)
            continue()
        endif()
        get_target_property(_type ${_t} TYPE)
        if(_type STREQUAL "EXECUTABLE" OR _type STREQUAL "MODULE_LIBRARY")
            target_link_options(${_t} PRIVATE ${PULP_TEST_DETERMINISTIC_LINK_OPTIONS})
            set_property(GLOBAL APPEND PROPERTY PULP_TEST_LINK_HANDLED "${_t}")
        endif()
    endforeach()
endfunction()

# Runs once at the end of every directory that declared a test suite. The
# carrier directory also sweeps every subdirectory beneath it, so a raw
# add_executable Catch2 target in test/web-compat (which never calls
# pulp_add_test_suite) is classified too. Rewrites the ledger afterwards.
function(_pulp_test_pch_finalize_directory)
    set(_dirs "${CMAKE_CURRENT_SOURCE_DIR}")
    if(CMAKE_CURRENT_SOURCE_DIR STREQUAL PULP_TEST_PCH_CARRIER_DIR)
        set(_pending "${CMAKE_CURRENT_SOURCE_DIR}")
        list(LENGTH _pending _n)
        while(_n GREATER 0)
            list(POP_FRONT _pending _d)
            get_property(_subs DIRECTORY "${_d}" PROPERTY SUBDIRECTORIES)
            foreach(_sub IN LISTS _subs)
                if(_sub MATCHES "^${CMAKE_SOURCE_DIR}/test/")
                    list(APPEND _dirs "${_sub}")
                    list(APPEND _pending "${_sub}")
                endif()
            endforeach()
            list(LENGTH _pending _n)
        endwhile()
    endif()
    foreach(_d IN LISTS _dirs)
        _pulp_test_pch_process_directory("${_d}")
        _pulp_test_link_process_directory("${_d}")
    endforeach()
    get_property(_ledger GLOBAL PROPERTY PULP_TEST_PCH_LEDGER)
    list(JOIN _ledger "\n" _body)
    file(WRITE "${CMAKE_BINARY_DIR}/pulp-test-pch.tsv"
        "# target\tstatus\tdetail  (status: pch = reuses carrier, skip = excluded, off = PULP_TEST_PCH=OFF)\n"
        "# generated by tools/cmake/PulpTestSuite.cmake at configure time\n"
        "${_body}\n")
endfunction()

# Arms the per-directory finalize pass the first time a suite is declared in
# a directory. Deferred so the pass sees the directory's final target state.
# In the carrier directory both carriers are created up front, so a
# subdirectory it adds later (test/web-compat) finds them at its own finalize.
function(_pulp_test_pch_arm_directory)
    get_property(_armed DIRECTORY PROPERTY _PULP_TEST_PCH_FINALIZE_ARMED)
    if(NOT _armed)
        set_property(DIRECTORY PROPERTY _PULP_TEST_PCH_FINALIZE_ARMED TRUE)
        cmake_language(DEFER CALL _pulp_test_pch_finalize_directory)
        if(PULP_TEST_PCH AND CMAKE_CURRENT_SOURCE_DIR STREQUAL PULP_TEST_PCH_CARRIER_DIR)
            _pulp_test_pch_carrier(_unused 20)
            _pulp_test_pch_carrier(_unused 23)
        endif()
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Test groups: several suites, one executable
#
# Every Catch2 executable statically links the whole pulp::view stack, so a
# manifest of N one-file suites costs N links of the same ~150 MiB of archives,
# N copies of them on disk, and N relinks whenever one core .cpp changes.
# A group is one executable that several suites compile into. Each suite keeps
# its own `pulp_add_test_suite` call, its own LABELS / TIMEOUT / PROPERTIES,
# and its own discovered test names: the group runs Catch2 with
# `--filenames-as-tags`, which tags every case with `[#<source stem>]`, and
# each member's discovery is scoped to its own sources' tags. CTest therefore
# sees exactly the tests and properties it saw before; only the executable
# behind them changes.
#
#     pulp_add_test_group(pulp-test-group-view LIBRARIES pulp::view pulp::state)
#     pulp_add_test_suite(pulp-test-widgets GROUP pulp-test-group-view)
#     pulp_add_test_suite(pulp-test-text-editor-mouse GROUP pulp-test-group-view
#         PROPERTIES RESOURCE_LOCK system-clipboard)
#
# Two constraints follow from sharing one process and one compile line:
#   * Catch2 refuses two cases with the same name, class and tags in one
#     binary, and CTest would register the same name twice even when the tags
#     differ. Rename one of them before grouping.
#   * A member may only name libraries the group already links. The group's
#     LIBRARIES define the compile line every member gets; a member that needs
#     something more belongs in a group that declares it (or on its own).
# Suites that need process isolation — a custom main(), a fixture they spawn
# by path, a codesign step on the binary, `-fno-exceptions` — stay ungrouped.
# RT allocation probe suites replace the global allocation operators, so they
# only ever share a group with other probe suites. So does a suite that must opt out of the shared
# Catch2 PCH: the PCH decision (above) is made once per executable, recorded
# in the ledger under the group's name, and NO_PCH is a pulp_add_test_group
# option, not a member one.
#
# A member whose tag expression matches no case would otherwise vanish from
# CTest without a diagnostic, so group discovery uses FAIL_IF_EMPTY and the
# build fails instead. Platform-gated sources that are intentionally empty on
# a configuration may opt into MAY_BE_EMPTY on that member; the opt-in is
# explicit and local, so unrelated tag drift still fails closed.
# ---------------------------------------------------------------------------

# Sets `out` to TRUE when the in-tree Vellum UI mode (PULP_UI_FROM_VELLUM_IN_TREE)
# retires test `name`: its subject is UI code the mode does not build
# (integrations/pulp-vellum/cmake/PulpVellumUiInTreeTests.cmake lists each one
# with the reason). Always FALSE outside that mode. A manifest that registers a
# test target itself, rather than through pulp_add_test_suite(), wraps the
# registration in `if(NOT <out>)`.
function(pulp_test_retired_in_vellum_mode name out)
    set(_retired FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_test_retired("${name}" _retired)
    endif()
    set(${out} ${_retired} PARENT_SCOPE)
endfunction()

# The editor half a format adapter test compiles beside the adapter. The default
# build compiles the create_view() GUI, which is built on Pulp's own view. The
# in-tree Vellum UI mode has no Pulp view, so there the same tests compile the
# editor-less halves a NO_EDITOR plug-in ships (vst3_no_editor.cpp, the CLAP
# adapter without PULP_CLAP_GUI), and the adapter behaviour they test runs
# unchanged.
#
# The Standalone a test of the Standalone core links: pulp::standalone, or in
# that mode, where the Standalone chrome does not build, the view-free core it
# is built from, pulp::standalone-contract.
if(PULP_UI_FROM_VELLUM_IN_TREE)
    set(PULP_TEST_STANDALONE pulp::standalone-contract)
    set(PULP_TEST_VST3_VIEW_SOURCE "${CMAKE_SOURCE_DIR}/core/format/src/vst3_no_editor.cpp")
    set(PULP_TEST_CLAP_GUI_DEFINITIONS "")
else()
    set(PULP_TEST_STANDALONE pulp::standalone)
    set(PULP_TEST_VST3_VIEW_SOURCE "${CMAKE_SOURCE_DIR}/core/format/src/vst3_plug_view.cpp")
    set(PULP_TEST_CLAP_GUI_DEFINITIONS PULP_CLAP_GUI=1)
endif()

# The same for a block that registers several tests: `out` is TRUE when the
# mode retires every one of `names` (each is reported), and the configure
# fails when it retires only some, since one guard cannot keep half a block.
function(pulp_tests_retired_in_vellum_mode out)
    set(_retired FALSE)
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        set(_kept "")
        foreach(_name IN LISTS ARGN)
            pulp_vellum_in_tree_test_retired("${_name}" _one)
            if(NOT _one)
                list(APPEND _kept "${_name}")
            endif()
        endforeach()
        if(NOT _kept)
            set(_retired TRUE)
        elseif(NOT _kept STREQUAL "${ARGN}")
            message(FATAL_ERROR
                "pulp_tests_retired_in_vellum_mode: ${_kept} are not retired, but the "
                "rest of their block is: ${ARGN}")
        endif()
    endif()
    set(${out} ${_retired} PARENT_SCOPE)
endfunction()

# pulp_add_test_group(NAME
#     [LIBRARIES lib1 lib2 ...]          # linked once; every member compiles against them
#     [INCLUDE_DIRS dir1 dir2 ...]
#     [COMPILE_DEFINITIONS def1 ...]
#     [NO_PCH]                           # the whole group compiles without the shared Catch2 PCH
# )
function(pulp_add_test_group NAME)
    set(options NO_PCH)
    set(oneValueArgs "")
    set(multiValueArgs LIBRARIES INCLUDE_DIRS COMPILE_DEFINITIONS)
    cmake_parse_arguments(G "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})
    if(G_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "pulp_add_test_group(${NAME}): unparsed arguments: ${G_UNPARSED_ARGUMENTS}")
    endif()
    if(TARGET ${NAME})
        message(FATAL_ERROR "pulp_add_test_group(${NAME}): target already exists")
    endif()
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_test_retired(${NAME} _pulp_group_retired)
        if(_pulp_group_retired)
            return()
        endif()
        pulp_vellum_in_tree_note_test_group(${NAME})
    endif()

    # Sources arrive through the members; a group nobody joins fails at
    # generate time with CMake's own "no sources" error, which is the right
    # outcome for a manifest that lost all its members to an if() guard.
    add_executable(${NAME})
    target_link_libraries(${NAME} PRIVATE ${G_LIBRARIES} Catch2::Catch2WithMain)
    if(G_INCLUDE_DIRS)
        target_include_directories(${NAME} PRIVATE ${G_INCLUDE_DIRS})
    endif()
    if(G_COMPILE_DEFINITIONS)
        target_compile_definitions(${NAME} PRIVATE ${G_COMPILE_DEFINITIONS})
    endif()
    set_target_properties(${NAME} PROPERTIES
        PULP_TEST_GROUP TRUE
        PULP_TEST_GROUP_LIBRARIES "${G_LIBRARIES}"
        PULP_TEST_GROUP_MEMBERS ""
        PULP_TEST_GROUP_SOURCES "")
    if(G_NO_PCH)
        set_target_properties(${NAME} PROPERTIES PULP_TEST_NO_PCH TRUE)
    endif()
    _pulp_test_pch_arm_directory()
endfunction()

# Adds a member suite's sources to its group and returns, in ${out_spec}, the
# Catch2 test-spec list that selects exactly that member's cases:
# `-#` (filenames as tags) followed by one `[#<stem>]<member_spec>` term per
# source, OR-ed with commas, with `~[.]` appended when the member's own spec
# names no positive pattern.
function(_pulp_test_group_attach GROUP MEMBER out_spec)
    set(options "")
    set(oneValueArgs TEST_SPEC)
    set(multiValueArgs SOURCES LIBRARIES INCLUDE_DIRS COMPILE_DEFINITIONS)
    cmake_parse_arguments(M "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if(NOT TARGET ${GROUP})
        message(FATAL_ERROR
            "pulp_add_test_suite(${MEMBER}): GROUP ${GROUP} is not a target; "
            "declare it first with pulp_add_test_group()")
    endif()
    get_target_property(_is_group ${GROUP} PULP_TEST_GROUP)
    if(NOT _is_group)
        message(FATAL_ERROR
            "pulp_add_test_suite(${MEMBER}): GROUP ${GROUP} was not created by "
            "pulp_add_test_group()")
    endif()

    get_target_property(_group_libs ${GROUP} PULP_TEST_GROUP_LIBRARIES)
    foreach(_lib IN LISTS M_LIBRARIES)
        if(NOT _lib IN_LIST _group_libs)
            message(FATAL_ERROR
                "pulp_add_test_suite(${MEMBER}): links ${_lib}, which group ${GROUP} "
                "does not. Every member compiles against the group's LIBRARIES; add "
                "${_lib} to the group or keep ${MEMBER} out of it.")
        endif()
    endforeach()

    if(M_TEST_SPEC MATCHES ",")
        message(FATAL_ERROR
            "pulp_add_test_suite(${MEMBER}): a grouped suite's TEST_SPEC must be a "
            "single tag expression (no ','); the group scopes it per source file")
    endif()

    # A standalone suite lists its cases with no spec, which leaves hidden
    # cases ([.tag]) out; Catch2 admits a hidden case only when the spec has a
    # positive pattern. A group's [#<stem>] term is always positive, so a
    # member whose own spec has none (empty, or only ~[...] exclusions) gets an
    # explicit ~[.] to keep listing exactly what it listed on its own.
    string(REGEX REPLACE "~\\[[^]]*\\]" "" _positive "${M_TEST_SPEC}")
    string(REGEX REPLACE "~\"[^\"]*\"" "" _positive "${_positive}")
    string(STRIP "${_positive}" _positive)
    set(_hidden_guard "")
    if(_positive STREQUAL "")
        set(_hidden_guard "~[.]")
    endif()

    get_target_property(_known_sources ${GROUP} PULP_TEST_GROUP_SOURCES)
    set(_terms "")
    foreach(_src IN LISTS M_SOURCES)
        get_filename_component(_abs "${_src}" ABSOLUTE)
        if(NOT _abs IN_LIST _known_sources)
            target_sources(${GROUP} PRIVATE "${_abs}")
            list(APPEND _known_sources "${_abs}")
        endif()
        if(M_COMPILE_DEFINITIONS)
            set_property(SOURCE "${_abs}" APPEND PROPERTY
                COMPILE_DEFINITIONS ${M_COMPILE_DEFINITIONS})
        endif()
        if(M_INCLUDE_DIRS)
            set_property(SOURCE "${_abs}" APPEND PROPERTY
                INCLUDE_DIRECTORIES ${M_INCLUDE_DIRS})
        endif()
        get_filename_component(_stem "${_abs}" NAME_WLE)
        list(APPEND _terms "[#${_stem}]${M_TEST_SPEC}${_hidden_guard}")
    endforeach()
    set_property(TARGET ${GROUP} PROPERTY PULP_TEST_GROUP_SOURCES "${_known_sources}")
    set_property(TARGET ${GROUP} APPEND PROPERTY PULP_TEST_GROUP_MEMBERS "${MEMBER}")

    list(JOIN _terms "," _expr)
    set(${out_spec} "-#" "${_expr}" PARENT_SCOPE)
endfunction()

# pulp_add_test_suite(NAME
#     [GROUP group]                      # compile into this pulp_add_test_group() executable
#     [SOURCES src1 src2 ...]            # default: derived "<NAME>.cpp" stripped of leading "pulp-test-"
#     [LIBRARIES lib1 lib2 ...]          # additional Pulp / system libraries (Catch2WithMain is always linked)
#     [TEST_SPEC "spec"]                 # catch_discover_tests TEST_SPEC
#     [TEST_PREFIX "prefix"]             # catch_discover_tests TEST_PREFIX
#     [LABELS "label1;label2"]           # catch_discover_tests PROPERTIES LABELS
#     [TIMEOUT seconds]                  # catch_discover_tests PROPERTIES TIMEOUT
#     [PROPERTIES name value ...]        # additional catch_discover_tests PROPERTIES
#     [DISCOVERY_ARGS arg1 arg2 ...]      # raw catch_discover_tests args
#     [INCLUDE_DIRS dir1 dir2 ...]       # extra include directories
#     [COMPILE_DEFINITIONS def1 ...]     # extra compile definitions
#     [NO_PCH]                           # compile without the shared Catch2 PCH
#     [MAY_BE_EMPTY]                     # allow zero cases for a gated member
# )
function(pulp_add_test_suite NAME)
    set(options NO_PCH MAY_BE_EMPTY)
    set(oneValueArgs TIMEOUT TEST_SPEC TEST_PREFIX GROUP)
    set(multiValueArgs SOURCES LIBRARIES INCLUDE_DIRS COMPILE_DEFINITIONS PROPERTIES DISCOVERY_ARGS LABELS)
    cmake_parse_arguments(P "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})
    if(P_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "pulp_add_test_suite(${NAME}): unparsed arguments: ${P_UNPARSED_ARGUMENTS}")
    endif()
    if(PULP_UI_FROM_VELLUM_IN_TREE)
        pulp_vellum_in_tree_test_retired(${NAME} _pulp_suite_retired)
        if(_pulp_suite_retired)
            # The Vellum suite lane rebuilds some retired suites against the
            # installed SDK, from exactly this registration (with the default
            # source below when SOURCES is not given).
            set(_pulp_recorded_sources ${P_SOURCES})
            if(NOT _pulp_recorded_sources)
                string(REGEX REPLACE "^pulp-test-" "" _stem "${NAME}")
                string(REPLACE "-" "_" _stem "${_stem}")
                set(_pulp_recorded_sources "test_${_stem}.cpp")
            endif()
            pulp_vellum_in_tree_record_suite(${NAME}
                SOURCES ${_pulp_recorded_sources} LIBRARIES ${P_LIBRARIES}
                INCLUDE_DIRS ${P_INCLUDE_DIRS} COMPILE_DEFINITIONS ${P_COMPILE_DEFINITIONS}
                TEST_SPEC "${P_TEST_SPEC}")
            return()
        endif()
    endif()
    if(P_MAY_BE_EMPTY AND NOT P_GROUP)
        message(FATAL_ERROR
            "pulp_add_test_suite(${NAME}): MAY_BE_EMPTY requires GROUP because "
            "standalone discovery does not use the grouped empty-case guard")
    endif()

    # Default source file: strip the conventional "pulp-test-" prefix and
    # append .cpp. Most existing test targets follow this convention so
    # the SOURCES argument is rarely needed.
    if(NOT P_SOURCES)
        string(REGEX REPLACE "^pulp-test-" "" _stem "${NAME}")
        string(REPLACE "-" "_" _stem "${_stem}")
        set(P_SOURCES "test_${_stem}.cpp")
    endif()

    set(_spec_args "")
    if(P_TEST_SPEC)
        set(_spec_args "${P_TEST_SPEC}")
    endif()

    if(P_GROUP)
        if(P_NO_PCH)
            message(FATAL_ERROR
                "pulp_add_test_suite(${NAME}): NO_PCH on a GROUP member. A group is one "
                "compile line, so the shared PCH is decided once per group: put NO_PCH on "
                "pulp_add_test_group(${P_GROUP}), or keep ${NAME} out of the group.")
        endif()
        set(_target "${P_GROUP}")
        _pulp_test_group_attach(${P_GROUP} ${NAME} _spec_args
            SOURCES ${P_SOURCES}
            LIBRARIES ${P_LIBRARIES}
            INCLUDE_DIRS ${P_INCLUDE_DIRS}
            COMPILE_DEFINITIONS ${P_COMPILE_DEFINITIONS}
            TEST_SPEC "${P_TEST_SPEC}")
    else()
        set(_target "${NAME}")
        add_executable(${NAME} ${P_SOURCES})
        target_link_libraries(${NAME} PRIVATE ${P_LIBRARIES} Catch2::Catch2WithMain)

        if(P_INCLUDE_DIRS)
            target_include_directories(${NAME} PRIVATE ${P_INCLUDE_DIRS})
        endif()
        if(P_COMPILE_DEFINITIONS)
            target_compile_definitions(${NAME} PRIVATE ${P_COMPILE_DEFINITIONS})
        endif()
        if(P_NO_PCH)
            set_target_properties(${NAME} PROPERTIES PULP_TEST_NO_PCH TRUE)
        endif()
    endif()
    _pulp_test_pch_arm_directory()

    # Discover Catch2 cases. Pass LABELS / TIMEOUT / additional properties
    # through if set so downstream `ctest -L <label>` and per-suite timeouts
    # keep working.
    set(_discover_args ${P_DISCOVERY_ARGS})
    if(_spec_args)
        list(APPEND _discover_args TEST_SPEC ${_spec_args})
    endif()
    if(P_GROUP AND NOT P_MAY_BE_EMPTY)
        list(APPEND _discover_args FAIL_IF_EMPTY)
    endif()
    if(P_TEST_PREFIX)
        list(APPEND _discover_args TEST_PREFIX "${P_TEST_PREFIX}")
    endif()
    if(P_LABELS OR P_TIMEOUT OR P_PROPERTIES)
        if(P_TIMEOUT OR P_PROPERTIES)
            list(APPEND _discover_args PROPERTIES)
            if(P_TIMEOUT)
                # Budgets are authored for an optimized build; a coverage tree
                # runs the same work at -O0 with instrumentation. Scaling here
                # keeps every suite's declared TIMEOUT honest in both without
                # each manifest having to know the build config.
                pulp_scaled_test_timeout(_pulp_timeout "${P_TIMEOUT}")
                list(APPEND _discover_args TIMEOUT "${_pulp_timeout}")
            endif()
            if(P_PROPERTIES)
                list(APPEND _discover_args ${P_PROPERTIES})
            endif()
        endif()
        if(P_LABELS)
            # LABELS is a first-class multi-value argument in PulpCatch.cmake.
            # Keep it last so arbitrary CTest property names cannot terminate it.
            list(APPEND _discover_args LABELS ${P_LABELS})
        endif()
    endif()
    catch_discover_tests(${_target} ${_discover_args})
    _pulp_test_data_register_suite(${NAME} ${_target} ${P_SOURCES})
endfunction()

# Proves, once per configure, that the toolchain can produce a libFuzzer
# binary the way this build asks for one, so a missing runtime fails at
# configure time with a named cause rather than at link time with a
# missing-library error. Two shapes: the compiler ships the driver
# (-fsanitize=fuzzer links), or PULP_FUZZ_RUNTIME_ARCHIVE names a driver
# archive and the compiler only has to accept -fsanitize=fuzzer-no-link.
function(pulp_check_libfuzzer_toolchain)
    if(NOT PULP_ENABLE_FUZZING)
        return()
    endif()
    # The probe result is cached by check_cxx_source_compiles, so it is only
    # reused while it still describes this configure: the same archive path
    # as last time, and that archive still on disk. A changed or removed
    # PULP_FUZZ_RUNTIME_ARCHIVE re-probes instead of inheriting an old TRUE.
    if(DEFINED PULP_HAVE_LIBFUZZER)
        if(DEFINED PULP_HAVE_LIBFUZZER_ARCHIVE
           AND "${PULP_HAVE_LIBFUZZER_ARCHIVE}" STREQUAL "${PULP_FUZZ_RUNTIME_ARCHIVE}"
           AND (NOT PULP_FUZZ_RUNTIME_ARCHIVE OR EXISTS "${PULP_FUZZ_RUNTIME_ARCHIVE}"))
            return()
        endif()
        unset(PULP_HAVE_LIBFUZZER CACHE)
    endif()
    include(CheckCXXSourceCompiles)
    set(_entry "extern \"C\" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long) { return 0; }")
    if(PULP_FUZZ_RUNTIME_ARCHIVE)
        if(NOT EXISTS "${PULP_FUZZ_RUNTIME_ARCHIVE}")
            message(FATAL_ERROR
                "PULP_FUZZ_RUNTIME_ARCHIVE does not exist: ${PULP_FUZZ_RUNTIME_ARCHIVE}")
        endif()
        set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer-no-link")
        set(CMAKE_REQUIRED_LIBRARIES "${PULP_FUZZ_RUNTIME_ARCHIVE}")
        check_cxx_source_compiles("${_entry}" PULP_HAVE_LIBFUZZER)
        unset(CMAKE_REQUIRED_LIBRARIES)
        set(_hint "the compiler rejected -fsanitize=fuzzer-no-link or could not link ${PULP_FUZZ_RUNTIME_ARCHIVE}")
    else()
        set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer")
        check_cxx_source_compiles("${_entry}" PULP_HAVE_LIBFUZZER)
        set(_hint "Apple's clang omits libclang_rt.fuzzer; use an LLVM that ships it, or point PULP_FUZZ_RUNTIME_ARCHIVE at one (Homebrew llvm@<N>/lib/clang/<N>/lib/darwin/libclang_rt.fuzzer_osx.a)")
    endif()
    unset(CMAKE_REQUIRED_FLAGS)
    set(PULP_HAVE_LIBFUZZER_ARCHIVE "${PULP_FUZZ_RUNTIME_ARCHIVE}" CACHE INTERNAL
        "PULP_FUZZ_RUNTIME_ARCHIVE the libFuzzer toolchain probe ran against")
    if(NOT PULP_HAVE_LIBFUZZER)
        message(FATAL_ERROR
            "PULP_ENABLE_FUZZING=ON but this toolchain cannot build a libFuzzer binary: ${_hint}.")
    endif()
endfunction()

# Gives one executable the libFuzzer driver. The tree is already compiled
# with the library-side list (coverage counters and the sanitizer, no driver);
# the target is where the driver's main enters: from the compiler through
# -fsanitize=fuzzer, or from PULP_FUZZ_RUNTIME_ARCHIVE when the compiler
# ships none, in which case the target keeps the library-side flags so the
# driver is not requested twice.
function(pulp_fuzz_instrument_target NAME)
    pulp_check_libfuzzer_toolchain()
    if(PULP_FUZZ_RUNTIME_ARCHIVE)
        list(JOIN PULP_FUZZ_LIBRARY_SANITIZERS "," _target_sanitizers)
        target_link_libraries(${NAME} PRIVATE "${PULP_FUZZ_RUNTIME_ARCHIVE}")
    else()
        set(_target_sanitizers "${PULP_FUZZ_SANITIZERS}")
    endif()
    target_compile_options(${NAME} PRIVATE -fsanitize=${_target_sanitizers} -fno-omit-frame-pointer)
    target_link_options(${NAME} PRIVATE -fsanitize=${_target_sanitizers})
endfunction()

# A libFuzzer target plus its bounded ctest smoke. Only meaningful under
# PULP_ENABLE_FUZZING (the caller guards the call); the smoke runs the target
# over its seed corpus for a fixed number of iterations so the required lane of
# a fuzzing build proves every target links, loads its seeds and survives a
# short mutation pass. The open-ended exploration budget belongs to the
# nightly workflow, which runs the same binaries with -max_total_time.
#
#   pulp_add_libfuzzer_target(<name>
#       SOURCES <src>...            fuzz entry point and oracles
#       LIBRARIES <lib>...          link line
#       CORPUS <dir>                seed corpus directory (absolute)
#       [INCLUDE_DIRECTORIES ...]   extra private include dirs
#       [RUNS <n>]                  mutation iterations for the smoke (default 2000)
#       [MAX_LEN <bytes>]           input ceiling for the smoke (default 65536)
#       [FIXTURES_REQUIRED <f>...]  ctest fixtures the smoke needs (a corpus generator))
function(pulp_add_libfuzzer_target NAME)
    cmake_parse_arguments(P "" "CORPUS;RUNS;MAX_LEN"
        "SOURCES;LIBRARIES;INCLUDE_DIRECTORIES;FIXTURES_REQUIRED" ${ARGN})
    if(NOT P_SOURCES OR NOT P_CORPUS)
        message(FATAL_ERROR "pulp_add_libfuzzer_target(${NAME}): SOURCES and CORPUS are required")
    endif()
    if(NOT P_RUNS)
        set(P_RUNS 2000)
    endif()
    if(NOT P_MAX_LEN)
        set(P_MAX_LEN 65536)
    endif()
    add_executable(${NAME} ${P_SOURCES})
    target_include_directories(${NAME} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/fuzz ${P_INCLUDE_DIRECTORIES})
    target_link_libraries(${NAME} PRIVATE ${P_LIBRARIES})
    pulp_fuzz_instrument_target(${NAME})
    # libFuzzer writes every new interesting input into the first corpus
    # directory it is given, so the smoke gets a scratch directory first and
    # the seeds second; a checked-in seed corpus is never grown by a test run.
    set(_scratch "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus/${NAME}-smoke")
    file(MAKE_DIRECTORY "${_scratch}")
    add_test(NAME ${NAME}-smoke
        COMMAND ${NAME} -runs=${P_RUNS} -max_len=${P_MAX_LEN} -seed=1 -timeout=25
            -rss_limit_mb=2048 "${_scratch}" "${P_CORPUS}")
    set_tests_properties(${NAME}-smoke PROPERTIES
        LABELS "fuzz;libfuzzer"
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:halt_on_error=1")
    if(P_FIXTURES_REQUIRED)
        set_tests_properties(${NAME}-smoke PROPERTIES FIXTURES_REQUIRED "${P_FIXTURES_REQUIRED}")
    endif()
endfunction()

# A Quality Lab pytest file as a ctest, registered only when
# PULP_AUDIO_QUALITY_LAB_GATE is on, where
# PULP_AUDIO_QUALITY_LAB_PYTHON names an interpreter with numpy, soundfile,
# quality_lab and pytest. Runs from the lab directory with its PYTHONPATH set;
# FILTER is a pytest -k expression; ENV adds NAME=value pairs (generator
# expressions allowed); LABELS extend "audio;quality-lab;dependency-gate".
# TEST_FILE is the file's path from the checkout root, spelled out so the
# unregistered-tests check, which reads manifests as text, sees it invoked.
#
#   pulp_add_quality_lab_pytest(<name>
#       TEST_FILE tools/audio/quality-lab/tests/<file.py>
#       [FILTER <pytest -k expression>]
#       [ENV <NAME=value> ...]
#       [LABELS <label> ...]
#       [TIMEOUT <seconds>])            default 120
function(pulp_add_quality_lab_pytest NAME)
    cmake_parse_arguments(Q "" "TEST_FILE;FILTER;TIMEOUT" "ENV;LABELS" ${ARGN})
    if(NOT PULP_AUDIO_QUALITY_LAB_GATE)
        return()
    endif()
    if(NOT Q_TEST_FILE)
        message(FATAL_ERROR "pulp_add_quality_lab_pytest(${NAME}): TEST_FILE is required")
    endif()
    if(NOT Q_TIMEOUT)
        set(Q_TIMEOUT 120)
    endif()
    set(_lab_dir "${CMAKE_SOURCE_DIR}/tools/audio/quality-lab")
    set(_args "${CMAKE_SOURCE_DIR}/${Q_TEST_FILE}" -q)
    if(Q_FILTER)
        list(APPEND _args -k "${Q_FILTER}")
    endif()
    add_test(NAME ${NAME}
        COMMAND "${PULP_AUDIO_QUALITY_LAB_PYTHON}" -m pytest ${_args})
    set(_env "PYTHONPATH=${_lab_dir}" ${Q_ENV})
    set(_labels audio quality-lab dependency-gate ${Q_LABELS})
    list(REMOVE_DUPLICATES _labels)
    set_tests_properties(${NAME} PROPERTIES
        WORKING_DIRECTORY "${_lab_dir}"
        ENVIRONMENT "${_env}"
        LABELS "${_labels}"
        TIMEOUT ${Q_TIMEOUT})
endfunction()

# The test directory compiles its shared support sources once (see
# PulpTestSharedObjects.cmake).
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL "${CMAKE_SOURCE_DIR}/test")
    pulp_test_shared_objects_arm()
    pulp_test_data_arm()
endif()
