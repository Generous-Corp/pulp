# experimental/pulp-rs — bridge `cargo build --release` into the
# CMake build graph so `cmake --build build` produces the Rust CLI
# binary alongside `pulp-cpp` (the C++ CLI), and `cmake --install`
# drops both under `${CMAKE_INSTALL_BINDIR}`.
#
# Binary layout: the Rust crate's `[[bin]]` is `pulp`, and the C++ target
# output is `pulp-cpp`. `cmake --install` drops both under the active prefix so
# Rust owns the user-facing command while C++ remains available for fallthrough.
#
# Escape hatches (in priority order):
#
#   1. CMake option `PULP_BUILD_RUST_CLI` (default ON) — let the
#      consumer disable Rust integration entirely without editing
#      env.
#   2. Env var `PULP_SKIP_RUST_CLI` — escape hatch for plugin-format-
#      only CI lanes that don't have a Rust toolchain available.
#   3. Cargo not on PATH — fail soft with a STATUS message; the
#      C++ CLI still builds.
#
# Cross-platform notes:
#
#   - Cargo emits `target/release/pulp` on Unix and
#     `target/release/pulp.exe` on Windows. Both are surfaced
#     under `${CMAKE_BINARY_DIR}` with the platform-correct suffix.
#   - The Rust crate is publishable standalone via plain
#     `cargo build` from `experimental/pulp-rs/`. This CMake file
#     is a packaging integration, not a build-system coupling.

option(PULP_BUILD_RUST_CLI "Build the experimental Rust CLI alongside pulp-cli" ON)

if(NOT PULP_BUILD_RUST_CLI)
    message(STATUS "pulp-rs: skipped (PULP_BUILD_RUST_CLI=OFF)")
    return()
endif()

if(DEFINED ENV{PULP_SKIP_RUST_CLI})
    message(STATUS "pulp-rs: skipped (PULP_SKIP_RUST_CLI is set)")
    return()
endif()

find_program(CARGO_EXECUTABLE cargo
    HINTS "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin")

if(NOT CARGO_EXECUTABLE)
    message(STATUS
        "pulp-rs: skipped (cargo not found on PATH; install Rust via "
        "https://rustup.rs or set PULP_SKIP_RUST_CLI=1 to silence "
        "this message)")
    return()
endif()

execute_process(
    COMMAND "${CARGO_EXECUTABLE}" --version
    RESULT_VARIABLE _pulp_rs_cargo_version_result
    OUTPUT_VARIABLE _pulp_rs_cargo_version_output
    ERROR_VARIABLE _pulp_rs_cargo_version_error
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_STRIP_TRAILING_WHITESPACE)

if(NOT _pulp_rs_cargo_version_result EQUAL 0)
    message(STATUS
        "pulp-rs: skipped (cargo at ${CARGO_EXECUTABLE} is not runnable; "
        "set PULP_SKIP_RUST_CLI=1 to silence this message)")
    return()
endif()

# `cargo` can be present without a working `rustc` — a partial Rust install
# (e.g. a Homebrew `cargo` with no rustup toolchain, or a CI runner where the
# toolchain was never completed). `cargo --version` still succeeds in that
# state, but `cargo build` then hard-fails with
# `error: could not execute process \`rustc -vV\``. Verify rustc is both found
# AND runnable so an incomplete toolchain SKIPS the experimental CLI instead of
# breaking the whole build (this is what wedged the required macOS CI lane).
# Honor Cargo's explicit compiler overrides before discovering the default.
# Bind the selected compiler below: PATH can otherwise make Cargo execute a
# different rustc from the one this configure validated (and miss target std).
if(NOT "$ENV{RUSTC}" STREQUAL "")
    set(RUSTC_EXECUTABLE "$ENV{RUSTC}")
elseif(NOT "$ENV{CARGO_BUILD_RUSTC}" STREQUAL "")
    set(RUSTC_EXECUTABLE "$ENV{CARGO_BUILD_RUSTC}")
else()
    find_program(RUSTC_EXECUTABLE rustc
        HINTS "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin")
endif()

if(NOT RUSTC_EXECUTABLE)
    message(STATUS
        "pulp-rs: skipped (cargo found at ${CARGO_EXECUTABLE} but rustc is not "
        "on PATH — incomplete Rust toolchain; run `rustup default stable` or "
        "set PULP_SKIP_RUST_CLI=1 to silence this message)")
    return()
endif()

execute_process(
    COMMAND "${RUSTC_EXECUTABLE}" --version
    RESULT_VARIABLE _pulp_rs_rustc_version_result
    OUTPUT_QUIET ERROR_QUIET)

if(NOT _pulp_rs_rustc_version_result EQUAL 0)
    message(STATUS
        "pulp-rs: skipped (rustc at ${RUSTC_EXECUTABLE} is not runnable; "
        "set PULP_SKIP_RUST_CLI=1 to silence this message)")
    return()
endif()

# On Windows, cargo resolves `link.exe` from PATH. Git for Windows puts
# `usr\bin\link.exe` (the coreutils `link`) ahead of MSVC's linker on some
# runners, and every build script then fails with "extra operand". Pin cargo to
# the linker CMake already selected for the MSVC toolchain, so the result does
# not depend on PATH order. Only the triple of the architecture CMake builds
# for is pinned; an explicit PULP_RUST_CLI_TARGET that is not an MSVC triple
# is left alone.
set(_pulp_rs_cargo_env "")
if(WIN32 AND CMAKE_LINKER AND EXISTS "${CMAKE_LINKER}"
   AND (NOT PULP_RUST_CLI_TARGET OR PULP_RUST_CLI_TARGET MATCHES "windows-msvc$"))
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _pulp_rs_arch)
    if(_pulp_rs_arch MATCHES "^(arm64|aarch64)$")
        set(_pulp_rs_msvc_triple_env "AARCH64_PC_WINDOWS_MSVC")
    elseif(_pulp_rs_arch MATCHES "^(amd64|x86_64)$")
        set(_pulp_rs_msvc_triple_env "X86_64_PC_WINDOWS_MSVC")
    endif()
    if(_pulp_rs_msvc_triple_env)
        set(_pulp_rs_cargo_env
            "CARGO_TARGET_${_pulp_rs_msvc_triple_env}_LINKER=${CMAKE_LINKER}")
        message(STATUS "pulp-rs: cargo linker pinned to ${CMAKE_LINKER}")
    endif()
endif()

# Pick the Cargo profile. Default to release for installable
# artifacts; let the build matrix override via PULP_RUST_CLI_PROFILE
# (e.g. "debug" for faster CI iteration where binary speed doesn't
# matter).
set(PULP_RUST_CLI_PROFILE "release" CACHE STRING
    "Cargo profile for pulp-rs (release|debug)")

# Optional Cargo target triple for cross-building the Rust CLI. The
# Linux-hosted macOS arm64 cross lane sets this to
# `aarch64-apple-darwin` so Cargo emits Mach-O binaries instead of the
# host's native ELF/PE. Native builds leave this empty and Cargo picks
# the host triple automatically.
set(PULP_RUST_CLI_TARGET "" CACHE STRING
    "Optional Cargo target triple for pulp-rs cross builds")

if(PULP_RUST_CLI_PROFILE STREQUAL "debug")
    set(_pulp_rs_cargo_args "")
    set(_pulp_rs_target_subdir "debug")
else()
    set(_pulp_rs_cargo_args "--release")
    set(_pulp_rs_target_subdir "release")
endif()

# --locked: the build uses the committed Cargo.lock exactly, and fails rather
# than rewriting it or resolving a crate version nobody reviewed. A disconnected
# configure (FETCHCONTENT_FULLY_DISCONNECTED ON) also keeps cargo off the
# network, resolving only from the local Cargo registry cache.
set(_pulp_rs_lock_args "--locked")
if(FETCHCONTENT_FULLY_DISCONNECTED)
    list(APPEND _pulp_rs_lock_args "--offline")
endif()
list(APPEND _pulp_rs_cargo_args ${_pulp_rs_lock_args})

if(PULP_RUST_CLI_TARGET)
    list(APPEND _pulp_rs_cargo_args "--target" "${PULP_RUST_CLI_TARGET}")
    set(_pulp_rs_target_subdir "${PULP_RUST_CLI_TARGET}/${_pulp_rs_target_subdir}")
endif()

# Cargo writes binaries to `target/<profile>/<bin>[.exe]`. Pin the
# target dir explicitly so out-of-source CMake builds don't sprawl
# Cargo state into the source tree (it would otherwise default to
# `experimental/pulp-rs/target/`).
set(_pulp_rs_target_dir "${CMAKE_CURRENT_BINARY_DIR}/cargo-target")
# Cargo emits `target/<profile>/pulp[.exe]`, matching the user-facing binary
# basename staged below.
set(_pulp_rs_bin_name "pulp${CMAKE_EXECUTABLE_SUFFIX}")
set(_pulp_rs_cargo_bin "${_pulp_rs_target_dir}/${_pulp_rs_target_subdir}/${_pulp_rs_bin_name}")
set(_pulp_rs_dest_bin   "${CMAKE_BINARY_DIR}/${_pulp_rs_bin_name}")

# Ninja decides whether cargo runs at all, so a no-op build never spawns it.
# The inputs come from two places:
#
#   - Cargo's own dep-info file (`target/<profile>/pulp.d`) lists every Rust
#     source rustc read, `include_str!` targets, `build.rs`, and the build
#     script's `rerun-if-changed` paths. It is the DEPFILE, so a new module or
#     a new embedded file is tracked without a hand-maintained list.
#   - The manifests are not in dep-info, so they are explicit DEPENDS.
#
# The `--release`/`--target` flags and PULP_RS_BUILD_VERSION are part of the
# command line, and Ninja re-runs an edge whose command changed.
#
# Ninja only honours a depfile whose first target is the edge's first OUTPUT,
# so Cargo's binary is that output. Cargo leaves the binary untouched when it
# decides nothing needs rebuilding (for example after a comment-only manifest
# edit), which would keep the edge dirty forever, so the command touches it.
set(_pulp_rs_manifest_inputs
    "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.lock"
    "${CMAKE_CURRENT_SOURCE_DIR}/rust-toolchain.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/build.rs")
add_custom_command(
    OUTPUT "${_pulp_rs_cargo_bin}" "${_pulp_rs_dest_bin}"
    COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env}
        "RUSTC=${RUSTC_EXECUTABLE}"
        "CARGO_TARGET_DIR=${_pulp_rs_target_dir}"
        "PULP_RS_BUILD_VERSION=${PROJECT_VERSION}"
        ${CARGO_EXECUTABLE} build ${_pulp_rs_cargo_args}
        --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
    COMMAND ${CMAKE_COMMAND} -E touch "${_pulp_rs_cargo_bin}"
    # Surface the binary at `${CMAKE_BINARY_DIR}/pulp[.exe]` so every
    # consumer (tests, scripts, packagers, the sandbox-e2e harness) has a
    # stable path independent of the Cargo target layout.
    COMMAND ${CMAKE_COMMAND} -E copy
        "${_pulp_rs_cargo_bin}" "${_pulp_rs_dest_bin}"
    DEPENDS ${_pulp_rs_manifest_inputs}
    DEPFILE "${_pulp_rs_target_dir}/${_pulp_rs_target_subdir}/pulp.d"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    COMMENT "Building pulp-rs (Rust CLI) via cargo (${PULP_RUST_CLI_PROFILE} profile)"
    USES_TERMINAL
    VERBATIM)

add_custom_target(pulp-rust-cli ALL
    DEPENDS "${_pulp_rs_cargo_bin}" "${_pulp_rs_dest_bin}")

# The create shell-out suite drives this front end's native --ci scaffold. test/
# is configured before this directory, so the binding is attached here.
if(TARGET pulp-test-cli-create-shellout)
    add_dependencies(pulp-test-cli-create-shellout pulp-rust-cli)
    target_compile_definitions(pulp-test-cli-create-shellout PRIVATE
        PULP_RUST_CLI_BINARY="${_pulp_rs_dest_bin}")
endif()

# PulpDependencies deliberately forces BUILD_TESTING=OFF so dependency
# subprojects do not register their own suites. PULP_BUILD_TESTS is Pulp's
# authoritative switch, and the top-level project has already called
# enable_testing() when it is true.
if(PULP_BUILD_TESTS)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)

    # Every cargo-driven test shares one target dir of its own and one
    # RESOURCE_LOCK. Pointing them at the build's cargo-target let ctest -j
    # start several `cargo test`s on one dir ("Blocking waiting for file lock
    # on build directory") and race the product build's cargo. The last path
    # component stays `target` so the upgrade guard still recognizes these
    # binaries as cargo build artifacts.
    #
    # Whichever of them runs first also compiles the crate and its dependencies,
    # which takes minutes on a small runner, so each sets its own TIMEOUT.
    set(_pulp_rs_test_target_dir "${CMAKE_CURRENT_BINARY_DIR}/cargo-test/target")

    add_test(NAME pulp-rust-gpu-trace-analysis-unit
        COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env}
            "RUSTC=${RUSTC_EXECUTABLE}"
            "CARGO_TARGET_DIR=${_pulp_rs_test_target_dir}"
            ${CARGO_EXECUTABLE} test ${_pulp_rs_lock_args}
            --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
            trace_gpu_analysis)
    set_tests_properties(pulp-rust-gpu-trace-analysis-unit
        PROPERTIES RESOURCE_LOCK pulp-rs-cargo-test LABELS "trace;gpu;rust" TIMEOUT 900)
    add_test(NAME pulp-rust-gpu-trace-analysis-integration
        COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env} "RUSTC=${RUSTC_EXECUTABLE}"
            ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_trace_gpu_analysis_integration.py"
            --cargo "${CARGO_EXECUTABLE}"
            --target-dir "${_pulp_rs_test_target_dir}"
            --manifest "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml")
    set_tests_properties(pulp-rust-gpu-trace-analysis-integration PROPERTIES
        RESOURCE_LOCK pulp-rs-cargo-test
        LABELS "trace;gpu;rust"
        TIMEOUT 900
        SKIP_RETURN_CODE 77)
    add_test(NAME pulp-rust-gpu-trace-analysis-ctest-selftest
        COMMAND ${Python3_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_trace_gpu_analysis_ctest.py")
    set_tests_properties(pulp-rust-gpu-trace-analysis-ctest-selftest
        PROPERTIES LABELS "trace;gpu;rust")

    # The stale-CLI guard: unit cases plus the real binary refusing, or
    # re-running through a checkout's own CLI, before any configure.
    add_test(NAME pulp-rust-stale-cli-guard
        COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env}
            "RUSTC=${RUSTC_EXECUTABLE}"
            "CARGO_TARGET_DIR=${_pulp_rs_test_target_dir}"
            ${CARGO_EXECUTABLE} test ${_pulp_rs_lock_args}
            --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
            stale_cli)
    set_tests_properties(pulp-rust-stale-cli-guard
        PROPERTIES RESOURCE_LOCK pulp-rs-cargo-test LABELS "cli;rust" TIMEOUT 900)

    # The whole crate's unit and integration tests. Only named slices above
    # used to run, which left ~94% of them (about 1,120 of 1,200) unexecuted
    # and let five go red on main unnoticed. trace_gpu_analysis_tool_test is
    # excluded here because it fails closed without the SDK-matched
    # trace_processor; pulp-rust-gpu-trace-analysis-integration runs it, or
    # reports the skip, when one is available. The file list is globbed so a
    # new tests/*.rs file is picked up at the next configure.
    file(GLOB _pulp_rs_test_sources CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.rs")
    set(_pulp_rs_test_target_args)
    foreach(_pulp_rs_test_source IN LISTS _pulp_rs_test_sources)
        get_filename_component(_pulp_rs_test_name "${_pulp_rs_test_source}" NAME_WE)
        if(NOT _pulp_rs_test_name STREQUAL "trace_gpu_analysis_tool_test")
            list(APPEND _pulp_rs_test_target_args --test "${_pulp_rs_test_name}")
        endif()
    endforeach()
    add_test(NAME pulp-rust-cli-cargo-tests
        COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env}
            "RUSTC=${RUSTC_EXECUTABLE}"
            "CARGO_TARGET_DIR=${_pulp_rs_test_target_dir}"
            ${CARGO_EXECUTABLE} test ${_pulp_rs_lock_args}
            --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
            --no-fail-fast --lib --bins ${_pulp_rs_test_target_args})
    set_tests_properties(pulp-rust-cli-cargo-tests PROPERTIES
        RESOURCE_LOCK pulp-rs-cargo-test
        LABELS "cli;rust"
        TIMEOUT 900)
    add_test(NAME pulp-rust-cli-doc-tests
        COMMAND ${CMAKE_COMMAND} -E env ${_pulp_rs_cargo_env}
            "RUSTC=${RUSTC_EXECUTABLE}"
            "CARGO_TARGET_DIR=${_pulp_rs_test_target_dir}"
            ${CARGO_EXECUTABLE} test ${_pulp_rs_lock_args}
            --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
            --doc)
    set_tests_properties(pulp-rust-cli-doc-tests PROPERTIES
        RESOURCE_LOCK pulp-rs-cargo-test
        LABELS "cli;rust"
        TIMEOUT 600)

    # A no-op build must not spawn cargo: the cargo step has to stay an edge
    # with real outputs, Cargo's dep-info as its depfile, and the manifests as
    # inputs. Skips (77) on non-Ninja generators.
    add_test(NAME rust-cli-build-edge COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/rust_cli_build_edge_check.py"
        --build-dir "${CMAKE_BINARY_DIR}")
    set_tests_properties(rust-cli-build-edge PROPERTIES
        LABELS "rust"
        SKIP_RETURN_CODE 77)
    add_test(NAME rust-cli-build-edge-selftest COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/test_rust_cli_build_edge_check.py")
    set_tests_properties(rust-cli-build-edge-selftest PROPERTIES
        LABELS "rust")

    # The installed launcher, native audio engine and stdio server form one
    # measurement path. Exercise their release layout outside the source tree.
    add_test(NAME pulp-audio-release-pair COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/test/test_audio_release_pair.py"
        "${_pulp_rs_dest_bin}" "$<TARGET_FILE:pulp-cli>" "$<TARGET_FILE:pulp-mcp>")
    set_tests_properties(pulp-audio-release-pair PROPERTIES
        LABELS "audio;cli;rust;mcp" TIMEOUT 120
        PULP_SELECT_WITH_TARGETS "pulp-rust-cli;pulp-cli;pulp-mcp")

    # This is the installed user-facing CLI (unlike the C++ pulp-cpp delegate).
    # Keep its bytes inside the Product B absence boundary after cargo stages it.
    add_test(NAME control-product-b-rust-cli-absence COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/scripts/control_product_b_absence_check.py"
        --root "${CMAKE_SOURCE_DIR}"
        --binary "${_pulp_rs_dest_bin}")
    # The check reads the staged binary, so a tree that has not built it leaves
    # this test to CI instead of failing on a missing file.
    set_tests_properties(control-product-b-rust-cli-absence PROPERTIES
        LABELS "inspect;control;docs"
        PULP_SELECT_WITH_TARGETS "pulp-rust-cli")
endif()

# Install into the active prefix's bindir so `cmake --install`
# emits both Rust `pulp` and C++ `pulp-cpp` side-by-side. We install
# the staged copy under
# `${CMAKE_BINARY_DIR}` (not the cargo-target subdir) so install
# behavior is independent of Cargo's internal layout.
set(_pulp_rs_install_bindir "${CMAKE_INSTALL_BINDIR}")
if(NOT _pulp_rs_install_bindir)
    set(_pulp_rs_install_bindir "bin")
endif()

# OPTIONAL because the staged binary only exists after the
# `pulp-rust-cli` target has been built. Target-specific flows
# (`cmake --build ... --target pulp-cli && cmake --install ...`)
# never trigger the cargo step, and would otherwise fail the
# install step trying to copy a file that was never produced.
install(PROGRAMS "${_pulp_rs_dest_bin}"
        DESTINATION "${_pulp_rs_install_bindir}"
        OPTIONAL)

message(STATUS "pulp-rs: enabled (cargo=${CARGO_EXECUTABLE}, profile=${PULP_RUST_CLI_PROFILE})")
