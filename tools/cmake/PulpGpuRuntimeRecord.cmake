# pulp_check_gpu_runtime_record(<prefix> <commit>)
#
# A published vellum-gpu-runtime archive carries gpu-runtime-artifact.json,
# naming the commit it was built from. Prefix mode builds against exactly the
# pin source mode would fetch, so an installed package without that record, or
# from any other commit, stops configure.
function(pulp_check_gpu_runtime_record prefix commit)
    set(_record "${prefix}/gpu-runtime-artifact.json")
    if(NOT EXISTS "${_record}")
        message(FATAL_ERROR
            "Pulp: ${prefix} has no gpu-runtime-artifact.json, so the commit it was built "
            "from cannot be checked against ${commit}")
    endif()
    file(READ "${_record}" _json)
    string(JSON _built ERROR_VARIABLE _error GET "${_json}" source_commit)
    if(_error OR NOT _built STREQUAL commit)
        message(FATAL_ERROR
            "Pulp: the gpu-runtime at ${prefix} was built from '${_built}', not the pinned ${commit}")
    endif()
endfunction()

# pulp_check_shared_gpu_runtime_source(<source-dir> <commit> <selected-from-shared-cache>)
#
# A shared-cache source for the gpu-runtime source build is keyed by the pinned
# commit, but the key is only a directory name, and a path cached by an earlier
# configure outlives a pin bump. The checkout must BE the pin, in content:
#  - HEAD is the pinned commit (read with replace refs off);
#  - every file of the sparse set a priming carries (gpu-runtime/, the root
#    CMakeLists.txt, cmake/; gpu-runtime reads the last two through ../) hashes
#    to the blob the pinned commit's tree names, computed from the bytes on disk;
#  - nothing else exists under those paths: no untracked or ignored file (a
#    gpu-runtime/cmake/renderer-lock.json would shadow the tracked lock), and
#    no skip-worktree or assume-unchanged bit that hides an edit from git.
# Any failure names ./setup.sh --deps-only, which replaces the entry.
#
# An empty <source-dir> selects nothing (FetchContent clones the pin). A source
# that did not come from the shared cache is a developer's own override
# (PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME or a -D): it stays theirs
# to point at another checkout, but CI (the CI environment variable set and not
# 0 or false) refuses it, because a CI build must compile the pinned commit.
# Refusing is simpler than verifying: no CI job has a reason to override.
function(pulp_check_shared_gpu_runtime_source dir commit is_shared)
    if("${dir}" STREQUAL "")
        return()
    endif()
    if(NOT is_shared)
        if((NOT "$ENV{CI}" STREQUAL "" AND NOT "$ENV{CI}" STREQUAL "0"
            AND NOT "$ENV{CI}" STREQUAL "false") OR "$ENV{GITHUB_ACTIONS}" STREQUAL "true")
            message(FATAL_ERROR
                "Pulp: CI builds gpu-runtime from the pinned ${commit}, but the source is "
                "overridden to ${dir} (PULP_FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME or "
                "FETCHCONTENT_SOURCE_DIR_VELLUM_GPU_RUNTIME); unset it")
        endif()
        return()
    endif()
    set(_hint "run ./setup.sh --deps-only to prime the shared cache at ${commit}")
    set(_paths gpu-runtime CMakeLists.txt cmake)
    if(NOT GIT_EXECUTABLE)
        find_program(GIT_EXECUTABLE NAMES git)
    endif()
    if(NOT GIT_EXECUTABLE)
        message(FATAL_ERROR "Pulp: git is needed to verify the shared gpu-runtime source ${dir}")
    endif()
    # The repository must be the directory's own .git, a real directory: a .git
    # file or symlink, or a core.worktree in its config, would point git at
    # another tree than the one on disk here.
    if(NOT IS_DIRECTORY "${dir}/.git" OR IS_SYMLINK "${dir}/.git")
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} has no real .git directory; ${_hint}")
    endif()
    # Replace refs and the process environment must not change what is read, and
    # git is told both the repository and the work tree rather than finding them.
    set(_git "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
        --unset=GIT_INDEX_FILE GIT_NO_REPLACE_OBJECTS=1 GIT_OPTIONAL_LOCKS=0
        "${GIT_EXECUTABLE}" --no-replace-objects -c core.quotepath=false
        "--git-dir=${dir}/.git" "--work-tree=${dir}")
    execute_process(COMMAND ${_git} rev-parse HEAD
        RESULT_VARIABLE _result OUTPUT_VARIABLE _head ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE WORKING_DIRECTORY "${dir}")
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} is not a git checkout; ${_hint}")
    endif()
    string(TOLOWER "${commit}" _pin)
    if(NOT _head STREQUAL _pin)
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} is at ${_head}, not the pinned "
            "${_pin}; ${_hint}")
    endif()

    # Object integrity: a tree or blob stored under another object's name would
    # make every later read here describe content that is not the pin.
    execute_process(COMMAND ${_git} fsck --no-dangling
        RESULT_VARIABLE _result OUTPUT_QUIET ERROR_QUIET WORKING_DIRECTORY "${dir}")
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR
            "Pulp: git fsck reports damaged or forged objects in the shared gpu-runtime "
            "source ${dir}; ${_hint}")
    endif()

    # Hidden-edit bits: ls-files -v tags skip-worktree 'S' and assume-unchanged
    # lowercase; every tracked file of the sparse set must be plain 'H'.
    execute_process(COMMAND ${_git} ls-files -v -- ${_paths}
        RESULT_VARIABLE _result OUTPUT_VARIABLE _flags ERROR_QUIET WORKING_DIRECTORY "${dir}")
    if(NOT _result EQUAL 0 OR _flags STREQUAL "")
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} lists no tracked files; ${_hint}")
    endif()
    string(REPLACE "\n" ";" _flag_lines "${_flags}")
    foreach(_line IN LISTS _flag_lines)
        if(NOT _line STREQUAL "" AND NOT _line MATCHES "^H ")
            message(FATAL_ERROR
                "Pulp: the shared gpu-runtime source ${dir} hides a change from git "
                "(skip-worktree or assume-unchanged: '${_line}'); ${_hint}")
        endif()
    endforeach()

    # Nothing untracked or ignored beside the tracked files.
    execute_process(COMMAND ${_git} status --porcelain --untracked-files=all --ignored
        -- ${_paths}
        RESULT_VARIABLE _result OUTPUT_VARIABLE _status ERROR_QUIET WORKING_DIRECTORY "${dir}")
    string(REGEX REPLACE "[^\n]*(^|/)\\.DS_Store\n?" "" _status "${_status}")
    if(NOT _result EQUAL 0 OR NOT _status STREQUAL "")
        string(REGEX REPLACE "\n.*" "" _first "${_status}")
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} differs from ${_pin} on disk "
            "(first difference: '${_first}'); ${_hint}")
    endif()

    # Content: hash each file on disk (no filters) against the pinned tree.
    execute_process(COMMAND ${_git} ls-tree -r ${_pin} -- ${_paths}
        RESULT_VARIABLE _result OUTPUT_VARIABLE _tree ERROR_QUIET WORKING_DIRECTORY "${dir}")
    if(NOT _result EQUAL 0 OR _tree STREQUAL "")
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} has no tree for ${_pin}; ${_hint}")
    endif()
    string(REPLACE "\n" ";" _tree_lines "${_tree}")
    set(_want "")
    set(_files "")
    set(_tree_paths "")
    foreach(_line IN LISTS _tree_lines)
        if(_line MATCHES "^[0-7]+ blob ([0-9a-f]+)\t(.+)$")
            list(APPEND _want "${CMAKE_MATCH_1}")
            string(APPEND _files "${CMAKE_MATCH_2}\n")
            list(APPEND _tree_paths "${CMAKE_MATCH_2}")
        elseif(NOT _line STREQUAL "")
            message(FATAL_ERROR
                "Pulp: the shared gpu-runtime source ${dir} has an unexpected tree entry "
                "'${_line}' at ${_pin}; ${_hint}")
        endif()
    endforeach()
    string(MD5 _tag "${dir}|${_pin}")
    set(_list "${CMAKE_BINARY_DIR}/_pulp_gpu_runtime_files_${_tag}.txt")
    file(WRITE "${_list}" "${_files}")
    execute_process(COMMAND ${_git} hash-object --no-filters --stdin-paths
        INPUT_FILE "${_list}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _have ERROR_QUIET
        WORKING_DIRECTORY "${dir}")
    file(REMOVE "${_list}")
    string(REGEX REPLACE "\n$" "" _have "${_have}")
    string(REPLACE "\n" ";" _have "${_have}")
    if(NOT _result EQUAL 0 OR NOT _have STREQUAL "${_want}")
        message(FATAL_ERROR
            "Pulp: the shared gpu-runtime source ${dir} has files that differ from the "
            "pinned ${_pin}, or are missing; ${_hint}")
    endif()

    # The files on disk under the sparse paths are exactly the tree's files, so
    # nothing a work-tree redirect or a hidden directory adds goes unseen.
    # (.DS_Store is Finder noise, never source.)
    file(GLOB_RECURSE _disk RELATIVE "${dir}" LIST_DIRECTORIES false
        "${dir}/gpu-runtime/*" "${dir}/cmake/*")
    if(EXISTS "${dir}/CMakeLists.txt")
        list(APPEND _disk "CMakeLists.txt")
    endif()
    list(FILTER _disk EXCLUDE REGEX "(^|/)\\.DS_Store$")
    list(SORT _disk)
    list(SORT _tree_paths)
    if(NOT _disk STREQUAL "${_tree_paths}")
        message(FATAL_ERROR
            "Pulp: the files on disk under the shared gpu-runtime source ${dir} are not "
            "exactly the files of ${_pin}; ${_hint}")
    endif()
endfunction()

# _pulp_gpu_runtime_check_contained(<real-prefix> <prefix> <relative-path>)
#
# Refuses a listed path that is not a plain file reached through plain
# directories beneath the prefix: no absolute or ".." component, no symlink at
# any component from the prefix down, and a resolved path that still starts with
# the resolved prefix. A symlinked directory would otherwise let the existence
# and sha256 checks read files outside the prefix.
function(_pulp_gpu_runtime_check_contained real_prefix prefix rel)
    if(rel STREQUAL "" OR IS_ABSOLUTE "${rel}")
        message(FATAL_ERROR
            "Pulp: the gpu-runtime at ${prefix} lists '${rel}', which is not a path "
            "beneath the prefix")
    endif()
    string(REPLACE "\\" "/" _norm "${rel}")
    string(REPLACE "/" ";" _parts "${_norm}")
    set(_walk "${prefix}")
    foreach(_part IN LISTS _parts)
        if(_part STREQUAL ".." OR _part STREQUAL "." OR _part STREQUAL "")
            message(FATAL_ERROR
                "Pulp: the gpu-runtime at ${prefix} lists '${rel}', which has a '${_part}' "
                "component and can leave the prefix")
        endif()
        set(_walk "${_walk}/${_part}")
        if(IS_SYMLINK "${_walk}")
            message(FATAL_ERROR
                "Pulp: ${_walk} in the gpu-runtime at ${prefix} is a symlink; every component "
                "of a listed path must be a plain file or directory beneath the prefix")
        endif()
    endforeach()
    if(NOT EXISTS "${_walk}" OR IS_DIRECTORY "${_walk}")
        message(FATAL_ERROR
            "Pulp: the gpu-runtime at ${prefix} lacks ${rel}; it does not match pulp.lock "
            "vellum.gpu_runtime_digest")
    endif()
    file(REAL_PATH "${_walk}" _real)
    string(FIND "${_real}" "${real_prefix}/" _at)
    if(NOT _at EQUAL 0)
        message(FATAL_ERROR
            "Pulp: ${rel} in the gpu-runtime at ${prefix} resolves to ${_real}, outside the "
            "prefix (${real_prefix})")
    endif()
endfunction()

# pulp_check_gpu_runtime_archive(<prefix> <archive> <locked-digest>)
#
# Binds an installed gpu-runtime prefix to the archive digest pulp.lock names
# (vellum.gpu_runtime_digest). The record's source_commit is self-reported, so
# it cannot vouch for the bytes. The archive is the thing the lock hashes, so:
#   1. the archive's own sha256 must equal the locked digest;
#   2. the gpu-runtime-artifact.json inside the archive must be byte-identical
#      to the prefix's, so the prefix claims exactly the locked archive's files;
#   3. every file that record lists must exist in the prefix with its recorded
#      sha256, and the prefix holds nothing else
#      (no extra or symlinked file can ride along), and no listed path may pass
#      through a symlink or resolve outside the prefix.
# A prefix whose archive is not supplied, or does not match, stops configure.
function(pulp_check_gpu_runtime_archive prefix archive locked_digest)
    if(archive STREQUAL "")
        message(FATAL_ERROR
            "Pulp: PULP_GPU_RUNTIME_PREFIX (${prefix}) cannot be matched to pulp.lock "
            "vellum.gpu_runtime_digest: set PULP_GPU_RUNTIME_ARCHIVE to the "
            "gpu-runtime archive the prefix was extracted from")
    endif()
    if(NOT EXISTS "${archive}")
        message(FATAL_ERROR "Pulp: gpu-runtime archive does not exist: ${archive}")
    endif()
    file(SHA256 "${archive}" _archive_digest)
    if(NOT _archive_digest STREQUAL locked_digest)
        message(FATAL_ERROR
            "Pulp: gpu-runtime archive digest mismatch against pulp.lock "
            "vellum.gpu_runtime_digest (lock ${locked_digest}, file ${_archive_digest})")
    endif()
    file(REAL_PATH "${prefix}" _real_prefix)
    _pulp_gpu_runtime_check_contained("${_real_prefix}" "${prefix}" "gpu-runtime-artifact.json")
    string(SHA256 _scratch_id "${archive}${prefix}")
    set(_scratch "${CMAKE_BINARY_DIR}/pulp-gpu-runtime-archive-${_scratch_id}")
    file(REMOVE_RECURSE "${_scratch}")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${_scratch}"
        PATTERNS gpu-runtime-artifact.json)
    if(NOT EXISTS "${_scratch}/gpu-runtime-artifact.json")
        message(FATAL_ERROR "Pulp: ${archive} carries no gpu-runtime-artifact.json")
    endif()
    file(SHA256 "${_scratch}/gpu-runtime-artifact.json" _archive_record)
    file(SHA256 "${prefix}/gpu-runtime-artifact.json" _prefix_record)
    file(REMOVE_RECURSE "${_scratch}")
    if(NOT _archive_record STREQUAL _prefix_record)
        message(FATAL_ERROR
            "Pulp: the gpu-runtime at ${prefix} is not the pulp.lock vellum.gpu_runtime_digest "
            "archive: its gpu-runtime-artifact.json differs from the archive's")
    endif()
    file(READ "${prefix}/gpu-runtime-artifact.json" _json)
    string(JSON _count ERROR_VARIABLE _error LENGTH "${_json}" files)
    if(_error OR _count EQUAL 0)
        message(FATAL_ERROR "Pulp: ${prefix}/gpu-runtime-artifact.json lists no files to verify")
    endif()
    set(_listed "gpu-runtime-artifact.json")
    math(EXPR _last "${_count} - 1")
    foreach(_index RANGE ${_last})
        string(JSON _path GET "${_json}" files ${_index} path)
        string(JSON _sha GET "${_json}" files ${_index} sha256)
        list(APPEND _listed "${_path}")
        _pulp_gpu_runtime_check_contained("${_real_prefix}" "${prefix}" "${_path}")
        file(SHA256 "${prefix}/${_path}" _actual)
        if(NOT _actual STREQUAL _sha)
            message(FATAL_ERROR
                "Pulp: ${_path} in the gpu-runtime at ${prefix} was changed after extraction "
                "(recorded ${_sha}, found ${_actual}); it does not match pulp.lock "
                "vellum.gpu_runtime_digest")
        endif()
    endforeach()
    file(GLOB_RECURSE _present RELATIVE "${prefix}" LIST_DIRECTORIES true "${prefix}/*")
    foreach(_file IN LISTS _present)
        if(IS_SYMLINK "${prefix}/${_file}")
            message(FATAL_ERROR
                "Pulp: the gpu-runtime at ${prefix} holds the symlink ${_file}; it does not "
                "match pulp.lock vellum.gpu_runtime_digest")
        endif()
        if(IS_DIRECTORY "${prefix}/${_file}")
            continue()
        endif()
        if(NOT _file IN_LIST _listed)
            message(FATAL_ERROR
                "Pulp: the gpu-runtime at ${prefix} holds ${_file}, which the locked archive "
                "does not; it does not match pulp.lock vellum.gpu_runtime_digest")
        endif()
    endforeach()
endfunction()

# pulp_check_gpu_runtime_benchmark_flavour(<interface-defs> <pulp_benchmark>)
#
# gpu-runtime's benchmark hooks change its GpuCompute vtable, and an image links
# one device library, so its flavour must equal the global PULP_BENCHMARK.
# VellumGpuRuntime::DeviceApi records the flavour in its interface definitions.
# Every consumer of the macro tests whether it is defined (#ifdef), so any
# GPU_RUNTIME_BENCHMARK entry, whatever its value (=0 included), is the
# benchmark flavour. An entry inside a generator expression cannot be read at
# configure time and is refused rather than guessed.
function(pulp_check_gpu_runtime_benchmark_flavour defs pulp_benchmark)
    set(_runtime OFF)
    foreach(_def IN LISTS defs)
        if(_def MATCHES "\\$<" AND _def MATCHES "GPU_RUNTIME_BENCHMARK")
            message(FATAL_ERROR
                "Pulp: gpu-runtime records GPU_RUNTIME_BENCHMARK through a generator "
                "expression ('${_def}'), so its benchmark flavour cannot be checked")
        elseif(_def MATCHES "^GPU_RUNTIME_BENCHMARK(=.*)?$")
            set(_runtime ON)
        endif()
    endforeach()
    if(pulp_benchmark)
        set(_pulp ON)
    else()
        set(_pulp OFF)
    endif()
    if(NOT _runtime STREQUAL _pulp)
        message(FATAL_ERROR
            "Pulp: PULP_BENCHMARK is ${_pulp}, but gpu-runtime was built with "
            "GPU_RUNTIME_BENCHMARK ${_runtime}; the benchmark flavour changes the "
            "GpuCompute vtable, so the two must agree")
    endif()
endfunction()

# pulp_promote_imported_targets_global(<targets-before>)
#
# Makes every imported target this directory gained since <targets-before> (its
# IMPORTED_TARGETS property read earlier) global, so directories added before the
# find can resolve them. An installed SDK's package config does not call this: a
# consumer may find Pulp in several sibling directories, and a global target
# would collide with the next directory's own definition.
# Every target the find created is promoted, so a transitive find_dependency()
# the package adds later would go global too.
function(pulp_promote_imported_targets_global before)
    get_directory_property(_after IMPORTED_TARGETS)
    foreach(_target IN LISTS _after)
        if(NOT _target IN_LIST before)
            get_target_property(_global ${_target} IMPORTED_GLOBAL)
            if(NOT _global)
                set_property(TARGET ${_target} PROPERTY IMPORTED_GLOBAL TRUE)
            endif()
        endif()
    endforeach()
endfunction()

# pulp_find_gpu_runtime_package(<version> <dir> <out-error>)
#
# Finds an installed VellumGpuRuntime package of exactly <version> in <dir> and
# checks that it carries the device layer Pulp forwards to. Sets <out-error>
# to an empty string on success, or to the reason it cannot be used.
#
# Components are checked here rather than requested from find_package(), so the
# reason a missing Dawn is refused names the Dawn build to fix.
# GPU_RUNTIME_SKIA_DIR (or GPU_RUNTIME_RENDERER_ARCHIVE) must name the locked
# Dawn build before the call.
function(pulp_find_gpu_runtime_package version dir out_error)
    # <dir> is a host path. A cross-compiling consumer (iOS) restricts package
    # searches to its sysroot, which would hide it.
    find_package(VellumGpuRuntime ${version} EXACT CONFIG QUIET
        PATHS "${dir}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
    set(_error "")
    if(NOT VellumGpuRuntime_FOUND)
        set(_error "no VellumGpuRuntime ${version} package in ${dir}")
        if(VellumGpuRuntime_NOT_FOUND_MESSAGE)
            string(APPEND _error ": ${VellumGpuRuntime_NOT_FOUND_MESSAGE}")
        endif()
    elseif(NOT VellumGpuRuntime_HAS_DEVICE OR
           (DEFINED VellumGpuRuntime_Device_FOUND AND NOT VellumGpuRuntime_Device_FOUND) OR
           (NOT TARGET VellumGpuRuntime::Dawn AND NOT TARGET gpu-runtime-dawn))
        set(_error
            "the VellumGpuRuntime package in ${dir} has no usable device library: it was "
            "built without one, or GPU_RUNTIME_SKIA_DIR ('${GPU_RUNTIME_SKIA_DIR}') does not "
            "hold the locked Dawn build")
    else()
        foreach(_target DeviceApi Bootstrap Device SkiaLogBridge)
            if(NOT TARGET VellumGpuRuntime::${_target})
                set(_error "the VellumGpuRuntime package in ${dir} lacks VellumGpuRuntime::${_target}")
                break()
            endif()
        endforeach()
    endif()
    set(${out_error} "${_error}" PARENT_SCOPE)
endfunction()
