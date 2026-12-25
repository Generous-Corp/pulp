# Give up on a connection that has gone silent for a minute, so git's and
# FetchContent's own retries can start. Without a limit the configure waits
# until the CI job ends. The environment reaches every dependency clone and its
# submodules; a caller's own values win.
if(NOT DEFINED ENV{GIT_HTTP_LOW_SPEED_LIMIT})
    set(ENV{GIT_HTTP_LOW_SPEED_LIMIT} 1)
endif()
if(NOT DEFINED ENV{GIT_HTTP_LOW_SPEED_TIME})
    set(ENV{GIT_HTTP_LOW_SPEED_TIME} 60)
endif()

function(pulp_default_fetchcontent_cache_root out_var)
    if(DEFINED ENV{PULP_SHARED_FETCHCONTENT_SOURCE_DIR} AND NOT "$ENV{PULP_SHARED_FETCHCONTENT_SOURCE_DIR}" STREQUAL "")
        set(${out_var} "$ENV{PULP_SHARED_FETCHCONTENT_SOURCE_DIR}" PARENT_SCOPE)
        return()
    endif()

    if(NOT "${PULP_SHARED_FETCHCONTENT_SOURCE_DIR}" STREQUAL "")
        set(${out_var} "${PULP_SHARED_FETCHCONTENT_SOURCE_DIR}" PARENT_SCOPE)
        return()
    endif()

    if(APPLE AND DEFINED ENV{HOME})
        set(${out_var} "$ENV{HOME}/Library/Caches/Pulp/fetchcontent-src" PARENT_SCOPE)
    elseif(WIN32)
        if(DEFINED ENV{LOCALAPPDATA} AND NOT "$ENV{LOCALAPPDATA}" STREQUAL "")
            set(${out_var} "$ENV{LOCALAPPDATA}/Pulp/fetchcontent-src" PARENT_SCOPE)
        elseif(DEFINED ENV{USERPROFILE} AND NOT "$ENV{USERPROFILE}" STREQUAL "")
            set(${out_var} "$ENV{USERPROFILE}/AppData/Local/Pulp/fetchcontent-src" PARENT_SCOPE)
        else()
            set(${out_var} "" PARENT_SCOPE)
        endif()
    else()
        if(DEFINED ENV{XDG_CACHE_HOME} AND NOT "$ENV{XDG_CACHE_HOME}" STREQUAL "")
            set(${out_var} "$ENV{XDG_CACHE_HOME}/pulp/fetchcontent-src" PARENT_SCOPE)
        elseif(DEFINED ENV{HOME})
            set(${out_var} "$ENV{HOME}/.cache/pulp/fetchcontent-src" PARENT_SCOPE)
        else()
            set(${out_var} "" PARENT_SCOPE)
        endif()
    endif()
endfunction()

function(pulp_configure_fetchcontent_base_dir)
    if(NOT WIN32)
        return()
    endif()

    if(DEFINED ENV{LOCALAPPDATA} AND NOT "$ENV{LOCALAPPDATA}" STREQUAL "")
        set(_pulp_fetchcontent_base "$ENV{LOCALAPPDATA}/Pulp/fc")
    elseif(DEFINED ENV{USERPROFILE} AND NOT "$ENV{USERPROFILE}" STREQUAL "")
        set(_pulp_fetchcontent_base "$ENV{USERPROFILE}/AppData/Local/Pulp/fc")
    else()
        set(_pulp_fetchcontent_base "${CMAKE_BINARY_DIR}/fc")
    endif()
    string(REPLACE "\\" "/" _pulp_fetchcontent_base "${_pulp_fetchcontent_base}")

    if(DEFINED FETCHCONTENT_BASE_DIR AND NOT "${FETCHCONTENT_BASE_DIR}" STREQUAL "")
        set(_pulp_automatic FALSE)
        if(DEFINED PULP_FETCHCONTENT_AUTOMATIC_BASE_DIR)
            if("${FETCHCONTENT_BASE_DIR}" STREQUAL "${PULP_FETCHCONTENT_AUTOMATIC_BASE_DIR}")
                set(_pulp_automatic TRUE)
            endif()
        else()
            # Migrate the old automatic per-user BINARY tree. Its exact path
            # and cache help identify it; other operator paths stay untouched.
            get_property(_pulp_base_help CACHE FETCHCONTENT_BASE_DIR PROPERTY HELPSTRING)
            if("${FETCHCONTENT_BASE_DIR}" STREQUAL "${_pulp_fetchcontent_base}"
               AND _pulp_base_help STREQUAL "Base directory for FetchContent dependency subbuilds")
                set(_pulp_automatic TRUE)
            endif()
        endif()
        if(NOT _pulp_automatic)
            set(PULP_FETCHCONTENT_AUTOMATIC_BASE_DIR "" CACHE INTERNAL
                "Last automatically selected FetchContent binary tree" FORCE)
            return()
        endif()
    endif()

    if(DEFINED ENV{PULP_FETCHCONTENT_BASE_DIR} AND NOT "$ENV{PULP_FETCHCONTENT_BASE_DIR}" STREQUAL "")
        set(FETCHCONTENT_BASE_DIR "$ENV{PULP_FETCHCONTENT_BASE_DIR}" CACHE PATH
            "Base directory for FetchContent dependency subbuilds" FORCE)
        set(PULP_FETCHCONTENT_AUTOMATIC_BASE_DIR "" CACHE INTERNAL
            "Last automatically selected FetchContent binary tree" FORCE)
        return()
    endif()

    # MSBuild still trips over MAX_PATH in generated FetchContent subbuilds.
    # Keep transient dependency build trees out of deep Actions workspaces.
    # Only immutable dependency SOURCES can be shared. Native ARM64 tooling,
    # ARM64EC plugins and x64 consumers must not overwrite each other's
    # compiled objects or generated headers in a common mbedtls-build, etc.
    set(_pulp_binary_identity "${CMAKE_BINARY_DIR}")
    if(EXISTS "${_pulp_binary_identity}")
        file(REAL_PATH "${_pulp_binary_identity}" _pulp_binary_identity)
    endif()
    string(REPLACE "\\" "/" _pulp_binary_identity "${_pulp_binary_identity}")
    cmake_path(NORMAL_PATH _pulp_binary_identity)
    string(REGEX REPLACE "/+$" "" _pulp_binary_identity "${_pulp_binary_identity}")
    string(TOLOWER "${_pulp_binary_identity}" _pulp_binary_identity)
    string(SHA256 _pulp_binary_key "${_pulp_binary_identity}")
    string(SUBSTRING "${_pulp_binary_key}" 0 16 _pulp_binary_key)
    string(APPEND _pulp_fetchcontent_base "/${_pulp_binary_key}")
    set(FETCHCONTENT_BASE_DIR "${_pulp_fetchcontent_base}" CACHE PATH
        "Base directory for FetchContent dependency subbuilds" FORCE)
    set(PULP_FETCHCONTENT_AUTOMATIC_BASE_DIR "${_pulp_fetchcontent_base}" CACHE INTERNAL
        "Last automatically selected FetchContent binary tree" FORCE)
    unset(_pulp_fetchcontent_base)
endfunction()

pulp_configure_fetchcontent_base_dir()

function(pulp_sanitize_cache_suffix input out_var)
    string(REGEX REPLACE "[^A-Za-z0-9._-]+" "_" sanitized "${input}")
    string(REGEX REPLACE "_+" "_" sanitized "${sanitized}")
    string(REGEX REPLACE "^_+|_+$" "" sanitized "${sanitized}")
    set(${out_var} "${sanitized}" PARENT_SCOPE)
endfunction()

function(pulp_register_fetchcontent_source name)
    set(options)
    set(one_value_args DIR REF)
    cmake_parse_arguments(PFC "${options}" "${one_value_args}" "" ${ARGN})

    string(TOUPPER "${name}" upper_name)
    string(TOLOWER "${name}" lower_name)
    set(fetchcontent_var "FETCHCONTENT_SOURCE_DIR_${upper_name}")
    set(shared_marker "PULP_FETCHCONTENT_SOURCE_IS_SHARED_${upper_name}")
    set(shared_path_marker "PULP_FETCHCONTENT_SHARED_SELECTED_PATH_${upper_name}")
    set(mutable_path_marker "PULP_FETCHCONTENT_MUTABLE_SELECTED_PATH_${upper_name}")
    # The registered REF is the pin a materialized git checkout must sit on.
    set(PULP_FETCHCONTENT_REGISTERED_REF_${upper_name} "${PFC_REF}" PARENT_SCOPE)

    set(expected_shared_candidate "")
    if(PULP_USE_SHARED_FETCHCONTENT_SOURCES)
        pulp_default_fetchcontent_cache_root(cache_root)
        if(NOT "${cache_root}" STREQUAL "")
            if(PFC_REF)
                pulp_sanitize_cache_suffix("${PFC_REF}" cache_suffix)
            endif()
            if(PFC_DIR)
                set(cache_dir "${PFC_DIR}")
            else()
                set(cache_dir "${lower_name}")
            endif()
            if(DEFINED cache_suffix AND NOT "${cache_suffix}" STREQUAL "")
                set(cache_dir "${cache_dir}-${cache_suffix}")
            endif()
            set(expected_shared_candidate "${cache_root}/${cache_dir}")
        endif()
    endif()

    if(DEFINED ${fetchcontent_var} AND NOT "${${fetchcontent_var}}" STREQUAL "")
        if(DEFINED ${shared_marker})
            set(source_is_shared "${${shared_marker}}")
            if(source_is_shared
               AND DEFINED ${mutable_path_marker}
               AND "${${mutable_path_marker}}" STREQUAL "${${fetchcontent_var}}")
                # The cache path was written by pulp_materialize... on the
                # previous configure. Restore the immutable origin before
                # deciding whether an operator changed the cache by hand.
                if(DEFINED ${shared_path_marker}
                   AND NOT "${${shared_path_marker}}" STREQUAL "")
                    set(${fetchcontent_var} "${${shared_path_marker}}" CACHE PATH
                        "Local source override for ${name}" FORCE)
                    set(${fetchcontent_var} "${${shared_path_marker}}")
                else()
                    set(source_is_shared FALSE)
                endif()
            endif()
            if(source_is_shared
               AND DEFINED ${shared_path_marker}
               AND NOT "${${shared_path_marker}}" STREQUAL "${${fetchcontent_var}}")
                # The cached automatic path was explicitly replaced by the
                # developer on this configure.
                set(source_is_shared FALSE)
            elseif(source_is_shared
                   AND NOT "${expected_shared_candidate}" STREQUAL ""
                   AND EXISTS "${expected_shared_candidate}"
                   AND NOT "${${fetchcontent_var}}" STREQUAL "${expected_shared_candidate}")
                # A pin or cache-root change moves automatic selections to the
                # new immutable cache without ever exposing the old cache to
                # Pulp's patch steps.
                set(${fetchcontent_var} "${expected_shared_candidate}" CACHE PATH
                    "Local source override for ${name}" FORCE)
            endif()
        else()
            # Migration from a build configured before the origin marker
            # existed. The prior implementation used this exact cache help
            # string for automatic selections; command-line and project-owned
            # overrides have different provenance even when they happen to
            # live beneath the cache root.
            get_property(existing_source_help CACHE ${fetchcontent_var} PROPERTY HELPSTRING)
            pulp_default_fetchcontent_cache_root(existing_cache_root)
            set(source_is_shared FALSE)
            if(existing_source_help STREQUAL "Local source override for ${name}"
               AND NOT "${existing_cache_root}" STREQUAL ""
               AND EXISTS "${existing_cache_root}")
                file(REAL_PATH "${existing_cache_root}" existing_cache_root_real)
                file(REAL_PATH "${${fetchcontent_var}}" existing_source_real)
                cmake_path(IS_PREFIX existing_cache_root_real "${existing_source_real}"
                    NORMALIZE source_is_shared)
            endif()
        endif()
        set(${shared_marker} ${source_is_shared} CACHE INTERNAL
            "Whether ${name} source was selected from Pulp's shared cache" FORCE)
        if(source_is_shared)
            set(${shared_path_marker} "${${fetchcontent_var}}" CACHE INTERNAL
                "Last automatic shared-cache path selected for ${name}" FORCE)
        else()
            unset(${shared_path_marker} CACHE)
            unset(${mutable_path_marker} CACHE)
        endif()
        if(EXISTS "${${fetchcontent_var}}")
            if(source_is_shared)
                message(STATUS "Pulp: using shared cache for ${name}: ${${fetchcontent_var}}")
            else()
                message(STATUS "Pulp: using explicit source override for ${name}: ${${fetchcontent_var}}")
            endif()
        else()
            message(WARNING "Pulp: explicit source override for ${name} does not exist: ${${fetchcontent_var}}")
        endif()
        return()
    endif()

    set(explicit_env "PULP_FETCHCONTENT_SOURCE_DIR_${upper_name}")
    set(candidate "")
    if(DEFINED ENV{${explicit_env}} AND NOT "$ENV{${explicit_env}}" STREQUAL "")
        set(candidate "$ENV{${explicit_env}}")
        set(source_label "env:${explicit_env}")
        set(source_is_shared FALSE)
    elseif(PULP_USE_SHARED_FETCHCONTENT_SOURCES)
        if(NOT "${expected_shared_candidate}" STREQUAL "")
            set(candidate "${expected_shared_candidate}")
            set(source_label "shared cache")
            set(source_is_shared TRUE)
        endif()
    endif()

    if("${candidate}" STREQUAL "")
        return()
    endif()

    if(EXISTS "${candidate}")
        set(${fetchcontent_var} "${candidate}" CACHE PATH "Local source override for ${name}" FORCE)
        set(${shared_marker} ${source_is_shared} CACHE INTERNAL
            "Whether ${name} source was selected from Pulp's shared cache" FORCE)
        if(source_is_shared)
            set(${shared_path_marker} "${candidate}" CACHE INTERNAL
                "Last automatic shared-cache path selected for ${name}" FORCE)
        else()
            unset(${shared_path_marker} CACHE)
            unset(${mutable_path_marker} CACHE)
        endif()
        message(STATUS "Pulp: using ${source_label} for ${name}: ${candidate}")
    elseif(DEFINED source_label AND source_label MATCHES "^env:")
        message(WARNING "Pulp: source override path for ${name} does not exist: ${candidate}")
    endif()
endfunction()

# Shared source caches are safe only while consumers treat them as immutable.
# Dependencies that Pulp patches during configure get a small build-local copy;
# explicit developer overrides remain untouched so dependency work can point at
# a writable checkout deliberately.
function(pulp_materialize_mutable_fetchcontent_source name)
    set(options)
    set(one_value_args PATCH_KEY)
    cmake_parse_arguments(PMFS "${options}" "${one_value_args}" "" ${ARGN})

    string(TOUPPER "${name}" upper_name)
    string(TOLOWER "${name}" lower_name)
    set(source_var "FETCHCONTENT_SOURCE_DIR_${upper_name}")
    set(shared_marker "PULP_FETCHCONTENT_SOURCE_IS_SHARED_${upper_name}")
    set(mutable_path_marker "PULP_FETCHCONTENT_MUTABLE_SELECTED_PATH_${upper_name}")
    if(NOT DEFINED ${source_var} OR "${${source_var}}" STREQUAL "")
        return()
    endif()

    # Explicit developer overrides are writable inputs, even when their path
    # happens to sit below the configured cache root. Only sources selected by
    # pulp_register_fetchcontent_source are immutable shared-cache entries.
    if(NOT DEFINED ${shared_marker} OR NOT ${${shared_marker}})
        return()
    endif()

    # Every automatic shared-cache selection is copied, even one that no
    # longer sits below the current cache root (a reconfigure with a different
    # root keeps the previous selection when the new root lacks it). Patching
    # such a selection in place would write into another build's shared cache.
    file(REAL_PATH "${${source_var}}" source_real)

    set(local_source "${CMAKE_BINARY_DIR}/_deps/pulp-mutable-${lower_name}-src")
    set(stamp "${local_source}/.pulp-source-key")
    # A git checkout is copied from its object store at HEAD, so whatever its
    # working tree holds (local edits, untracked or ignored files) never
    # reaches the patched copy. The commit is part of the stamp.
    set(source_commit "")
    if(EXISTS "${source_real}/.git")
        find_package(Git QUIET)
        if(GIT_FOUND)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${source_real}" rev-parse HEAD
                RESULT_VARIABLE commit_result
                OUTPUT_VARIABLE source_commit
                ERROR_QUIET
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(NOT commit_result EQUAL 0)
                set(source_commit "")
            endif()
        endif()
    endif()
    # A shared-cache entry is keyed by its registered REF, but the key is
    # only a directory name: nothing else proves the checkout inside it is
    # the pinned commit. When the REF is a commit hash and the source is a
    # git checkout, the two must agree before the tree is copied and
    # patched. Tarball sources and symbolic REFs carry no HEAD to compare.
    set(registered_ref "${PULP_FETCHCONTENT_REGISTERED_REF_${upper_name}}")
    string(TOLOWER "${registered_ref}" registered_ref)
    if(source_commit AND registered_ref MATCHES "^[0-9a-f]+$"
       AND NOT source_commit MATCHES "^${registered_ref}")
        message(FATAL_ERROR
            "Pulp: ${name} shared source ${source_real} is at commit "
            "${source_commit}, but pulp_register_fetchcontent_source pinned "
            "${registered_ref}. Refusing to patch a tree that is not the "
            "registered pin; re-run ./setup.sh or point "
            "FETCHCONTENT_SOURCE_DIR_${upper_name} at the pinned checkout.")
    endif()
    set(expected_stamp "${source_real}\n${PMFS_PATCH_KEY}\n${source_commit}\n")
    set(current_stamp "")
    if(EXISTS "${stamp}")
        file(READ "${stamp}" current_stamp)
    endif()
    if(NOT current_stamp STREQUAL expected_stamp)
        file(REMOVE_RECURSE "${local_source}")
        file(MAKE_DIRECTORY "${local_source}")
        if(source_commit)
            set(archive "${CMAKE_BINARY_DIR}/_deps/pulp-mutable-${lower_name}.tar")
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${source_real}" archive --format=tar --output "${archive}" "${source_commit}"
                RESULT_VARIABLE archive_result)
            if(NOT archive_result EQUAL 0)
                message(FATAL_ERROR "Pulp: could not export ${name} ${source_commit} from ${source_real}")
            endif()
            file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${local_source}")
            file(REMOVE "${archive}")
        else()
            file(COPY "${source_real}/" DESTINATION "${local_source}" PATTERN ".git" EXCLUDE)
        endif()
        file(WRITE "${stamp}" "${expected_stamp}")
    endif()

    # Keep FetchContent's cache-visible source path aligned with the mutable
    # copy. Consumers that read the cache directly must never rediscover the
    # immutable shared checkout after this function returns.
    set(${source_var} "${local_source}" CACHE PATH
        "Local source override for ${name}" FORCE)
    set(${mutable_path_marker} "${local_source}" CACHE INTERNAL
        "Last build-local mutable source path selected for ${name}" FORCE)
    set(${source_var} "${local_source}" PARENT_SCOPE)
    message(STATUS "Pulp: using build-local mutable copy for ${name}: ${local_source}")
endfunction()

include("${CMAKE_CURRENT_LIST_DIR}/PulpWgpuNative.cmake")

# Register the wgpu-native runtime archive FetchContent will consume, and point
# it at a digest-verified tree (see PulpWgpuNative.cmake). Sets
# PULP_WGPU_NATIVE_ASSET and PULP_WGPU_NATIVE_SOURCE_DIR in the caller's scope.
#   ARCH — the architecture WebGPU-distribution will request (its ARCH
#          variable). Passing it keeps the asset Pulp verifies identical to the
#          one the upstream script would download.
function(pulp_register_wgpu_native_precompiled_source version)
    cmake_parse_arguments(PWN "" "ARCH" "" ${ARGN})
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows" AND CMAKE_GENERATOR_PLATFORM)
        string(TOUPPER "${CMAKE_GENERATOR_PLATFORM}" _wgpu_target_platform)
        if(_wgpu_target_platform MATCHES "(^|,)(ARM64EC|ARM64X)(,|$)")
            message(FATAL_ERROR
                "Pulp: no pinned wgpu-native provider exists for "
                "${CMAKE_GENERATOR_PLATFORM}; refusing to fall back to a pure "
                "ARM64 or x64 archive")
        endif()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Windows")
        set(url_os "windows")
        if(MSVC)
            set(url_compiler "msvc")
        else()
            set(url_compiler "gnu")
        endif()
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(url_os "linux")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        set(url_os "macos")
    else()
        return()
    endif()

    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" arch)
    # WebGPU-distribution maps a 64-bit-processor host building 32-bit code to
    # i686 (its detect_system_architecture()); mirror it.
    if((arch STREQUAL "amd64" OR arch STREQUAL "x86_64") AND CMAKE_SIZEOF_VOID_P EQUAL 4)
        set(arch "i686")
    endif()
    # On Apple, CMAKE_SYSTEM_PROCESSOR reports the HOST arch. Select the wgpu
    # slice from the TARGET arch (CMAKE_OSX_ARCHITECTURES) instead, so a cross
    # or Intel-thin build caches/fetches the matching slice rather than the
    # host's. A universal (arm64;x86_64) or unset value keeps the host arch as
    # the single-slice placeholder — the fat dylib is fabricated separately by
    # PulpWgpuUniversal.cmake, which overrides IMPORTED_LOCATION. This mirrors
    # the ARCH override PulpDependencies.cmake applies before fetching wgpu.
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_OSX_ARCHITECTURES)
        set(_wgpu_has_arm64 FALSE)
        set(_wgpu_has_x86_64 FALSE)
        if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
            set(_wgpu_has_arm64 TRUE)
        endif()
        if(CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
            set(_wgpu_has_x86_64 TRUE)
        endif()
        if(_wgpu_has_arm64 AND _wgpu_has_x86_64)
            # universal — keep the host arch placeholder (see comment above)
        elseif(_wgpu_has_x86_64)
            set(arch "x86_64")
        elseif(_wgpu_has_arm64)
            set(arch "arm64")
        endif()
    endif()
    if(PWN_ARCH)
        string(TOLOWER "${PWN_ARCH}" arch)
    endif()
    if(arch STREQUAL "amd64")
        set(url_arch "x86_64")
    elseif(arch STREQUAL "x86_64")
        set(url_arch "x86_64")
    elseif(arch STREQUAL "arm64")
        set(url_arch "aarch64")
    elseif(arch STREQUAL "aarch64")
        set(url_arch "aarch64")
    elseif(arch STREQUAL "x86")
        set(url_arch "i686")
    elseif(arch STREQUAL "i686")
        set(url_arch "i686")
    else()
        return()
    endif()

    set(url_name "wgpu-${url_os}-${url_arch}")
    if(DEFINED url_compiler)
        set(url_name "${url_name}-${url_compiler}")
    endif()
    set(url_name "${url_name}-release")

    pulp_register_fetchcontent_source("${url_name}" DIR "${url_name}" REF "${version}")

    pulp_wgpu_native_select_source("${url_name}" "${version}" _verified_dir)
    string(TOUPPER "${url_name}" _upper)
    # A normal variable shadows the cache entry pulp_register_fetchcontent_source
    # may have written, so FetchContent sees only the verified tree.
    set(FETCHCONTENT_SOURCE_DIR_${_upper} "${_verified_dir}" PARENT_SCOPE)
    set(PULP_WGPU_NATIVE_ASSET "${url_name}" PARENT_SCOPE)
    set(PULP_WGPU_NATIVE_SOURCE_DIR "${_verified_dir}" PARENT_SCOPE)
endfunction()
