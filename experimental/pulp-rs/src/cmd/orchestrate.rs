//! Orchestrator subcommands — `build`, `test`, `run`, `clean`, `status`.
//!
//! # Why one module, not five
//!
//! Each of these commands is at most ~50 LOC of Rust: they all share
//! the "find project root, plan an invocation, delegate to a
//! [`Spawner`]" shape. A module-per-command split would just
//! duplicate boilerplate; one module with focused free functions is
//! easier to test and easier to read.
//!
//! The split with `cmd::dev` / `cmd::docs` / `cmd::design` /
//! `cmd::create` is deliberate — those commands bring subsystems the
//! orchestrators don't touch (watch loops, docs index YAML, template
//! tree, `design_binding`).
//!
//! # Command coverage
//!
//! | Command  | Runtime behavior                                           |
//! |----------|------------------------------------------------------------|
//! | `build`  | Configure + build via `cmake`; watch/validate/install delegate. |
//! | `test`   | Delegates to `ctest --output-on-failure`.                  |
//! | `run`    | Finds a standalone binary under `build/`.                  |
//! | `clean`  | Removes `build/`.                                         |
//! | `status` | Reports root/branch/build/mode and SDK details.            |
//! | `cache`  | Status + clean are Rust-native; `fetch` delegates to C++.  |
//!
//! # `build` delegation vs C++
//!
//! - **`--watch` delegates.** The C++ watcher is a cross-platform
//!   `FSEvents` / `ReadDirectoryChangesW` / inotify polyfill. The Rust
//!   path keeps normal configure/build native, but forwards watch mode
//!   to `pulp-cpp`.
//! - **`--install` delegates.** The C++ path owns the macOS plugin
//!   install destinations and validation gate, so Rust recognizes the
//!   flags and forwards the install branch rather than passing them to
//!   `cmake --build`.
//! - **No `--local` SDK build path.** That path calls
//!   `ensure_checkout_sdk` which runs `setup.sh --deps-only` and a
//!   bespoke `cmake --install` chain. The Rust port assumes a
//!   pre-built SDK is already at `$PULP_HOME/sdk/<version>/`.

use std::io::Write;
use std::path::{Path, PathBuf};

use serde_json::json;

use super::aax_sdk;
use super::affected;
use crate::build_context::{inspect_cmake_build_context, mismatch_message, CMakeBuildContext};
use crate::build_parallelism;
use crate::config::pulp_home;
use crate::error::{CliError, Result};
use crate::proc::{Invocation, Spawner};
use crate::project::{self, ActiveProject};

// ── build ────────────────────────────────────────────────────────────

/// Flag surface for `pulp-rs build`.
///
/// `--watch`, `--validate`, and `--install` delegate to `pulp-cpp` for
/// the C++ watcher, validator chain, and macOS install pipeline.
/// `--test` stays Rust-native and runs `ctest` after a successful build.
#[derive(Debug, Default, Clone)]
pub struct BuildArgs {
    /// Original CLI tail after `build`. Used to preserve spelling and
    /// ordering when a delegated branch needs to call `pulp-cpp`.
    pub raw_tail: Vec<String>,
    /// Extra args to pass to `cmake --build` (e.g. `--target`, `-j`).
    pub passthrough: Vec<String>,
    /// Forced JS engine selection (`auto|quickjs|jsc|v8`).
    pub js_engine: Option<String>,
    /// `--watch` — delegates to `pulp-cpp` when set.
    pub watch: bool,
    /// `--test` — run `ctest` after a successful build.
    pub test: bool,
    /// `--validate` — run plugin validators after a successful build
    /// (delegates to `pulp-cpp`; needs validator-chain parity to run
    /// Rust-native).
    pub validate: bool,
    /// `--install` — after build, validate and copy plugin bundles to
    /// the user's macOS plug-in folders. Delegates to `pulp-cpp`.
    pub install: bool,
    /// `--skip-validation` — debug-only escape hatch for `--install`.
    /// Only valid when paired with `--install`.
    pub skip_validation: bool,
    /// `--all` — build every target instead of the targets affected by
    /// the working diff (the default in a source checkout).
    pub all: bool,
    /// `--check-identity` — verify `.pulp/identity.lock` matches the
    /// current plugin identity before configuring.
    pub check_identity: bool,
    /// `--allow-identity-change` — paired with `--check-identity`,
    /// treats drift as a soft warning instead of failing the build.
    /// Mirrors `pulp identity check --allow-identity-change`.
    pub allow_identity_change: bool,
    /// `--trace` — configure with `-DPULP_TRACING=ON` into `build-trace/`.
    /// Development only: the resulting binaries carry Perfetto and are
    /// rejected by the ship guard.
    pub trace: bool,
    /// `--allow-tracing` — required to pair `--trace` with `--install`, so a
    /// traced plug-in never reaches the user's plug-in folder by accident.
    pub allow_tracing: bool,
    /// `--format <fmt>` / `-f <fmt>` — build a web plugin format instead of
    /// the native one. `wam` (Emscripten → AudioWorklet) or `wclap` (wasi-sdk
    /// → CLAP-in-WebAssembly). `None` builds the native plugin formats.
    pub web_format: Option<String>,
    /// `--seed-build[=<donor>]` — before the first configure of a source
    /// checkout whose build dir does not exist yet, clone a sibling
    /// worktree's warm Ninja build dir (APFS copy-on-write, no data copied)
    /// and retarget it, so the first build compiles and links only what
    /// differs from the donor. `auto` picks the eligible worktree closest to
    /// HEAD. Every unsupported case (other platform, cross-volume, no warm
    /// Ninja donor, build type mismatch) falls back to a plain configure.
    /// `PULP_SEED_BUILD=1|auto|<donor>` opts in without the flag.
    pub seed_build: Option<String>,
    /// `--examples` — configure a source checkout with
    /// `-DPULP_BUILD_EXAMPLES=ON`. A fresh dev configure leaves examples off.
    pub examples: bool,
    /// `--dev-shared`: link plug-in modules against the development-only
    /// shared Pulp runtime (`-DPULP_DEV_SHARED_UI=ON`). Without it a build
    /// switches a dev-shared build dir back to static links, because `pulp
    /// build` output is what the ship commands accept.
    pub dev_shared: bool,
}

/// Parse `pulp-rs build` flags.
#[must_use]
/// Reject flag combinations that would produce a tracing-enabled artifact
/// somewhere it does not belong.
///
/// A traced build links Perfetto and carries the retained ship sentinel, so it
/// must stay a development artifact. Copying one into the user's plug-in folder
/// is the first step toward a DAW loading it, so `--install` has to be said out
/// loud. Web plugin formats build through a different toolchain entirely and
/// have no Perfetto backend at all, so the combination is a mistake rather than
/// a limitation worth silently ignoring.
pub fn check_trace_flags(args: &BuildArgs) -> Result<()> {
    if args.allow_tracing && !args.trace {
        return Err(CliError::BadUsage(
            "--allow-tracing only applies with --trace".to_owned(),
        ));
    }
    if args.install && args.trace && !args.allow_tracing {
        return Err(CliError::BadUsage(
            "--install with --trace would install a tracing-enabled build; pass \
             --allow-tracing if that is genuinely what you want"
                .to_owned(),
        ));
    }
    if args.trace && args.web_format.is_some() {
        return Err(CliError::BadUsage(
            "--trace cannot be combined with --format wam|wclap (Perfetto tracing \
             is a native-toolchain feature)"
                .to_owned(),
        ));
    }
    Ok(())
}

pub fn parse_build_args(args: &[String]) -> BuildArgs {
    let mut out = BuildArgs::default();
    out.raw_tail = args.to_vec();
    let mut i = 0;
    while i < args.len() {
        let a = &args[i];
        match a.as_str() {
            "--watch" | "-w" => out.watch = true,
            "--test" | "-t" => out.test = true,
            "--validate" => out.validate = true,
            "--install" => out.install = true,
            "--skip-validation" => out.skip_validation = true,
            "--all" => out.all = true,
            "--trace" => out.trace = true,
            "--allow-tracing" => out.allow_tracing = true,
            "--check-identity" => out.check_identity = true,
            "--allow-identity-change" => out.allow_identity_change = true,
            "--examples" => out.examples = true,
            "--dev-shared" => out.dev_shared = true,
            // Consumed by the stale-CLI and SDK-compatibility guards before
            // dispatch; it must not reach `cmake --build`.
            "--allow-unsupported-sdk" => {}
            "--seed-build" => out.seed_build = Some(SEED_AUTO.to_owned()),
            _ if a.starts_with("--seed-build=") => {
                out.seed_build = Some(seed_build_value(a.trim_start_matches("--seed-build=")));
            }
            // `--format <fmt>` / `-f <fmt>` consume the next token as the value.
            "--format" | "-f" => {
                if i + 1 < args.len() {
                    out.web_format = Some(args[i + 1].clone());
                    i += 1;
                }
            }
            _ if a.starts_with("--format=") => {
                out.web_format = Some(a.trim_start_matches("--format=").to_owned());
            }
            _ if a.starts_with("-f=") => {
                out.web_format = Some(a.trim_start_matches("-f=").to_owned());
            }
            _ if a.starts_with("--js-engine=") => {
                out.js_engine = Some(a.trim_start_matches("--js-engine=").to_owned());
            }
            _ => out.passthrough.push(a.clone()),
        }
        i += 1;
    }
    out
}

fn build_delegate_argv(args: &BuildArgs) -> Vec<String> {
    let tail = if args.raw_tail.is_empty() {
        let mut synthesized = Vec::new();
        if args.watch {
            synthesized.push("--watch".to_owned());
        }
        if args.test {
            synthesized.push("--test".to_owned());
        }
        if args.validate {
            synthesized.push("--validate".to_owned());
        }
        if args.install {
            synthesized.push("--install".to_owned());
        }
        if args.skip_validation {
            synthesized.push("--skip-validation".to_owned());
        }
        if args.trace {
            synthesized.push("--trace".to_owned());
        }
        if args.allow_tracing {
            synthesized.push("--allow-tracing".to_owned());
        }
        if let Some(engine) = &args.js_engine {
            synthesized.push(format!("--js-engine={engine}"));
        }
        if args.examples {
            synthesized.push("--examples".to_owned());
        }
        if args.dev_shared {
            synthesized.push("--dev-shared".to_owned());
        }
        synthesized.extend(args.passthrough.clone());
        synthesized
    } else {
        args.raw_tail.clone()
    };

    let mut argv = vec!["build".to_owned()];
    argv.extend(
        tail.into_iter()
            .filter(|arg| arg != "--check-identity" && arg != "--allow-identity-change"),
    );
    argv
}

/// Run `pulp-rs build` with the system spawner.
///
/// # Errors
///
/// See [`build_with`].
pub fn build<S: Spawner>(
    cwd: &Path,
    args: &BuildArgs,
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    let Some(proj) = project::resolve(cwd) else {
        return Err(CliError::Other(
            "not in a Pulp project directory".to_owned(),
        ));
    };
    build_with(&proj, args, spawner, out)
}

/// Run `pulp-rs build` against a resolved project. Exposed for tests.
///
/// # Errors
///
/// Propagates spawn/fallthrough failures. Non-zero child exit codes
/// are returned as `Ok(rc)` so callers can forward them to the shell.
pub fn build_with<S: Spawner>(
    proj: &ActiveProject,
    args: &BuildArgs,
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    let skip_dependency_bootstrap =
        std::env::var_os("PULP_SKIP_DEPENDENCY_BOOTSTRAP").is_some_and(|value| value != "0");
    let env_seed = std::env::var(SEED_ENV).ok();
    if args.seed_build.is_none() {
        if let Some(v) = env_seed.as_deref().map(str::trim).filter(|v| !v.is_empty() && *v != "0") {
            let mut args = args.clone();
            args.seed_build = Some(seed_build_value(v));
            return build_with_dependency_policy(proj, &args, spawner, out, skip_dependency_bootstrap);
        }
    }
    build_with_dependency_policy(proj, args, spawner, out, skip_dependency_bootstrap)
}

/// `--seed-build` with no value, and the spelling `PULP_SEED_BUILD=1` share.
pub const SEED_AUTO: &str = "auto";
/// Environment opt-in for `--seed-build` (`1`/`auto`, or a donor path).
pub const SEED_ENV: &str = "PULP_SEED_BUILD";
/// The seeding script inside a source checkout.
pub const SEED_SCRIPT_RELATIVE: &str = "tools/scripts/seed_build_dir.py";
/// Exit code the seeding script uses for "not applicable here" (nothing was
/// left behind), as opposed to a failure.
const SEED_UNSUPPORTED_RC: i32 = 3;

fn seed_build_value(raw: &str) -> String {
    match raw.trim() {
        "" | "1" | "true" | "yes" => SEED_AUTO.to_owned(),
        v => v.to_owned(),
    }
}

/// Seed `build_dir` from a warm sibling worktree before the first configure.
///
/// Best-effort by design: the script leaves nothing behind when it declines
/// (exit 3) or fails, and the caller then configures from scratch exactly as
/// it would have without the flag. A seeded dir carries the donor's
/// CMakeCache.txt, so the ordinary "is it configured?" check downstream sees
/// it as configured and the first build is the retarget's leftover edges.
fn seed_build_dir<S: Spawner>(
    proj: &ActiveProject,
    build_dir: &Path,
    donor: &str,
    args: &BuildArgs,
    spawner: &S,
    out: &mut impl Write,
) -> Result<()> {
    if proj.standalone {
        writeln!(out, "--seed-build applies to a Pulp source checkout only; configuring from scratch")
            .map_err(io_err)?;
        return Ok(());
    }
    if args.trace {
        writeln!(out, "--seed-build does not apply to a traced build dir; configuring from scratch")
            .map_err(io_err)?;
        return Ok(());
    }
    if build_dir.exists() {
        writeln!(
            out,
            "--seed-build: {} already exists; leaving it as is",
            build_dir.display()
        )
        .map_err(io_err)?;
        return Ok(());
    }
    let script = proj.root.join(SEED_SCRIPT_RELATIVE);
    if !script.is_file() {
        writeln!(
            out,
            "--seed-build: {SEED_SCRIPT_RELATIVE} is missing from this checkout; configuring from scratch"
        )
        .map_err(io_err)?;
        return Ok(());
    }
    let (Some(parent), Some(name)) = (build_dir.parent(), build_dir.file_name()) else {
        return Ok(());
    };
    if parent != proj.root {
        writeln!(
            out,
            "--seed-build: build dir {} is not directly under the checkout; configuring from scratch",
            build_dir.display()
        )
        .map_err(io_err)?;
        return Ok(());
    }
    let build_type = std::env::var("PULP_BUILD_TYPE")
        .ok()
        .map(|v| v.trim().to_owned())
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| DEFAULT_BUILD_TYPE.to_owned());
    let inv = Invocation::new("python3")
        .arg(script.to_string_lossy().into_owned())
        .arg("--from")
        .arg(donor)
        .arg("--to")
        .arg(proj.root.to_string_lossy().into_owned())
        .arg("--build-dir")
        .arg(name.to_string_lossy().into_owned())
        .arg("--build-type")
        .arg(build_type)
        .arg("--examples")
        .arg(if args.examples { "on" } else { "off" })
        .cwd(&proj.root);
    writeln!(out, "Seeding {} from a warm sibling build dir", build_dir.display()).map_err(io_err)?;
    match spawner.run(&inv)? {
        0 => {}
        SEED_UNSUPPORTED_RC => {
            writeln!(out, "--seed-build: not applicable here (see above); configuring from scratch")
                .map_err(io_err)?;
        }
        rc => {
            writeln!(out, "--seed-build: seeding failed (rc={rc}); configuring from scratch")
                .map_err(io_err)?;
        }
    }
    Ok(())
}

fn build_with_dependency_policy<S: Spawner>(
    proj: &ActiveProject,
    args: &BuildArgs,
    spawner: &S,
    out: &mut impl Write,
    skip_dependency_bootstrap: bool,
) -> Result<i32> {
    if args.skip_validation && !args.install {
        return Err(CliError::BadUsage(
            "--skip-validation only applies with --install".to_owned(),
        ));
    }
    check_trace_flags(args)?;

    // Web plugin formats build through a different toolchain and build dir, and
    // are not part of the native install/validate/watch pipelines.
    if let Some(fmt) = &args.web_format {
        if args.install || args.validate || args.watch {
            return Err(CliError::BadUsage(
                "--format wam|wclap cannot be combined with --install, --validate, or --watch \
                 (web plugin formats build to .wasm and are not installed to native plug-in folders)"
                    .to_owned(),
            ));
        }
        return build_web(proj, fmt, args, spawner, out);
    }

    if args.install && args.watch {
        // Preserve the C++ parser's exact rejection for the dangerous
        // install+watch pairing.
        let cpp_argv = build_delegate_argv(args);
        let stub = "pulp-rs build --install --watch: install/watch validation stays on the \
                    C++ parser; install pulp-cpp to enable.";
        let rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub)?;
        return Ok(rc);
    }

    if args.trace && proj.standalone {
        // A consumer project cannot compile Perfetto in by itself — tracing
        // lives in the SDK archives. The C++ delegate already owns SDK
        // resolution, so it also owns the "does this SDK actually trace?"
        // check rather than a second, drifting copy here.
        let cpp_argv = build_delegate_argv(args);
        let stub = "pulp build --trace for a standalone project needs the SDK resolver;                     install pulp-cpp to enable.";
        let rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub)?;
        return Ok(rc);
    }

    if args.check_identity {
        // Refuse to configure / build when the project's current
        // plugin identity has drifted from `.pulp/identity.lock`
        // without `--allow-identity-change`. Runs early so a doomed
        // build doesn't waste a configure step.
        let cmake = proj.root.join("CMakeLists.txt");
        let sub = crate::cmd::identity::IdentityCmd::Check {
            allow_change: args.allow_identity_change,
        };
        let rc = crate::cmd::identity::run(&proj.root, &cmake, &sub, out)?;
        if rc != 0 {
            return Ok(rc);
        }
    }

    if args.install {
        // C++ owns the validated install path. Keep Rust-only identity
        // flags out of the delegated argv so `cmd_build.cpp` does not
        // pass them through to `cmake --build`.
        let cpp_argv = build_delegate_argv(args);
        let stub =
            "pulp-rs build --install: install pipeline is not ported; install pulp-cpp to enable.";
        let rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub)?;
        return Ok(rc);
    }

    if args.watch {
        // Route --watch through the C++ binary if it's on PATH,
        // otherwise fall back to the stub so users in a Rust-only
        // sandbox still see a clear error.
        let cpp_argv = crate::fallthrough::current_argv_tail();
        let stub = "pulp-rs build --watch: watch loop is not ported; install pulp-cpp to enable.";
        let rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub)?;
        return Ok(rc);
    }
    if args.validate {
        // Delegate the entire `build --validate` invocation to
        // pulp-cpp so the validator chain (pluginval / auval /
        // clap-validator) runs against the same build. Fall back to
        // a warning + continued Rust build when pulp-cpp is absent,
        // preserving behavior for Rust-only sandboxes.
        let cpp_argv = crate::fallthrough::current_argv_tail();
        match crate::fallthrough::delegate(&cpp_argv)? {
            crate::fallthrough::Outcome::Delegated(rc) => return Ok(rc),
            crate::fallthrough::Outcome::Disabled | crate::fallthrough::Outcome::NotFound => {
                writeln!(
                    out,
                    "pulp-rs build --validate: validator chain not ported; \
                     install pulp-cpp to enable. Continuing without validation."
                )
                .map_err(io_err)?;
            }
        }
    }

    let build_dir = if args.trace {
        proj.trace_build_dir()
    } else {
        proj.build_dir.clone()
    };
    if reject_stale_cmake_context(proj, &build_dir, out)? {
        return Ok(1);
    }
    // Seeding clones a donor tree whose build.ninja names the checkout's
    // dependency links (external/vst3sdk, ...). A fresh worktree has none until
    // the dependency bootstrap runs, so it runs first; otherwise the seed
    // cannot plan and the build falls back to configuring from scratch.
    let mut dependencies_prepared = false;
    if let Some(donor) = &args.seed_build {
        if !proj.standalone && !args.trace && !build_dir.exists() && !skip_dependency_bootstrap {
            let setup = checkout_dependency_invocation(proj)?;
            writeln!(out, "Preparing shared checkout dependencies").map_err(io_err)?;
            let rc = spawner.run(&setup)?;
            if rc != 0 {
                return Ok(rc);
            }
            dependencies_prepared = true;
        }
        seed_build_dir(proj, &build_dir, donor, args, spawner, out)?;
    }
    let configured = if args.trace {
        // Only a cache that really says PULP_TRACING=ON counts as configured.
        // Reusing a stale untraced cache under this path is exactly how a
        // "trace" tree ends up unable to trace.
        proj.trace_build_configured()
    } else {
        proj.is_configured()
    };
    let ninja_available = !cfg!(windows) && crate::proc::which("ninja").is_some();
    let build_type_env = std::env::var("PULP_BUILD_TYPE").ok();
    let mut existing_cache = std::fs::read_to_string(build_dir.join("CMakeCache.txt")).ok();
    let migrated = migrate_stale_build_dir(
        &build_dir,
        &ConfigureDefaults {
            existing_cache: existing_cache.as_deref(),
            ninja_available,
            build_type_env: build_type_env.as_deref(),
            examples: args.examples,
            source_checkout: !proj.standalone,
        },
        out,
    )?;
    if migrated {
        existing_cache = None;
    }
    let examples_requested_but_off = args.examples
        && !proj.standalone
        && existing_cache
            .as_deref()
            .is_some_and(|cache| cmake_cache_value(cache, "PULP_BUILD_EXAMPLES") == Some("OFF"));
    // Focused builds select from the CMake file-API codemodel, which only a
    // configure that finds the query already in place produces.
    let focus = affected::build_enabled(proj, args.all, &args.passthrough);
    if focus {
        affected::ensure_query(&build_dir)?;
    }

    let dev_shared_env = std::env::var(DEV_SHARED_UI_OPTION).ok();
    let dev_shared_change = dev_shared_ui_change(
        existing_cache.as_deref(),
        dev_shared_ui_wanted(args.dev_shared, dev_shared_env.as_deref()),
    );
    let mut needs_configure = migrated
        || !configured
        || (!proj.standalone && !proj.checkout_dependencies_enabled())
        || examples_requested_but_off
        || dev_shared_change.is_some();
    if focus && !needs_configure && !affected::reply_available(&build_dir) {
        writeln!(
            out,
            "Configuring once to record the CMake codemodel that focused builds select from"
        )
        .map_err(io_err)?;
        needs_configure = true;
    }
    // A standalone project configures against the SDK its pulp.toml selects.
    // Without CMAKE_PREFIX_PATH, find_package(Pulp) takes whatever Pulp
    // package is first on CMake's search path, or none. A cache that already
    // records the prefix keeps it across reconfigures, so only a fresh or
    // migrated build dir needs one supplied.
    let mut standalone_prefix = None;
    if needs_configure
        && proj.standalone
        && existing_cache
            .as_deref()
            .and_then(|cache| cmake_cache_value(cache, "CMAKE_PREFIX_PATH"))
            .map_or(true, str::is_empty)
    {
        standalone_prefix = crate::standalone_sdk::installed_sdk_dir(&proj.root);
        if standalone_prefix.is_none() {
            // No installed SDK matches. The C++ delegate owns the rest of the
            // resolution: it downloads a pinned SDK or builds one from a checkout.
            let cpp_argv = build_delegate_argv(args);
            let stub = "pulp build: no installed Pulp SDK matches this project's pulp.toml, \
                        and fetching one needs pulp-cpp next to pulp. Run `pulp sdk install`.";
            let rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub)?;
            return Ok(rc);
        }
    }
    if needs_configure {
        if !proj.standalone {
            if dependencies_prepared {
                // Already ran ahead of the seed attempt.
            } else if skip_dependency_bootstrap {
                writeln!(
                    out,
                    "Warning: skipping checkout dependency bootstrap because \
                     PULP_SKIP_DEPENDENCY_BOOTSTRAP is set"
                )
                .map_err(io_err)?;
            } else {
                let setup = checkout_dependency_invocation(proj)?;
                writeln!(out, "Preparing shared checkout dependencies").map_err(io_err)?;
                let rc = spawner.run(&setup)?;
                if rc != 0 {
                    return Ok(rc);
                }
            }
        }

        let mut cfg = Invocation::new("cmake")
            .arg("-B")
            .arg(build_dir.to_string_lossy().into_owned())
            .arg("-S")
            .arg(proj.root.to_string_lossy().into_owned());
        if !proj.standalone {
            cfg = cfg.arg("-DPULP_REQUIRE_CHECKOUT_DEPENDENCIES=ON");
        }
        if let Some(sdk) = &standalone_prefix {
            cfg = cfg.arg(format!("-DCMAKE_PREFIX_PATH={}", sdk.display()));
        }
        if args.trace {
            cfg = cfg.arg("-DPULP_TRACING=ON");
        }
        if let Some(ref e) = args.js_engine {
            cfg = cfg.arg(format!("-DPULP_JS_ENGINE={e}"));
        }
        if let Some(on) = dev_shared_change {
            cfg = cfg.arg(format!(
                "-D{DEV_SHARED_UI_OPTION}={}",
                if on { "ON" } else { "OFF" }
            ));
            if !on {
                writeln!(
                    out,
                    "Switching {} back to static plug-in links ({DEV_SHARED_UI_OPTION}=OFF); \
                     `pulp dev` and `pulp loop` turn it on",
                    build_dir.display()
                )
                .map_err(io_err)?;
            }
        }
        for arg in configure_default_args(&ConfigureDefaults {
            existing_cache: existing_cache.as_deref(),
            ninja_available,
            build_type_env: build_type_env.as_deref(),
            examples: args.examples,
            source_checkout: !proj.standalone,
        }) {
            cfg = cfg.arg(arg);
        }
        writeln!(out, "Configuring {}", proj.root.display()).map_err(io_err)?;
        let rc = spawner.run(&cfg)?;
        if rc != 0 {
            return Ok(rc);
        }
    }

    let selection = if focus {
        affected::select(proj, &build_dir, spawner, out)?
    } else {
        None
    };
    let mut passthrough = args.passthrough.clone();
    let mut skip_build = false;
    match &selection {
        Some(sel) => {
            writeln!(out, "{}", sel.banner).map_err(io_err)?;
            if sel.is_focused() {
                if sel.targets.is_empty() {
                    skip_build = true;
                } else {
                    passthrough.push("--target".to_owned());
                    passthrough.extend(sel.targets.iter().cloned());
                }
            }
        }
        None if focus => {
            writeln!(
                out,
                "FULL: building all targets (affected-target selection unavailable)"
            )
            .map_err(io_err)?;
        }
        None => {}
    }
    let (build, plan) = build_parallelism::finish_build_command_planned(
        Invocation::new("cmake")
            .arg("--build")
            .arg(build_dir.to_string_lossy().into_owned()),
        &passthrough,
    );
    let rc = if skip_build {
        0
    } else {
        let started = std::time::SystemTime::now();
        let clock = std::time::Instant::now();
        let rc = spawner.run(&build)?;
        crate::build_metrics::record(
            &proj.root,
            &crate::build_metrics::BuildMetric {
                started,
                duration: clock.elapsed(),
                exit_code: rc,
                jobs: crate::build_metrics::plan_jobs(&plan),
                grant: crate::build_metrics::grant_name(&plan),
                targets: crate::build_metrics::targets_in(&plan.passthrough),
                total_targets: selection
                    .as_ref()
                    .filter(|s| s.is_focused())
                    .map(|s| s.total_targets),
            },
        );
        rc
    };
    if rc != 0 {
        return Ok(rc);
    }

    // Silence after a traced build is the same defect as a mislabelled traced
    // SDK: the developer paid for tracing and is left guessing how to collect
    // one. Always name the build tree and the next command.
    if args.trace {
        writeln!(
            out,
            "{}",
            trace_next_steps(&build_dir.display().to_string())
        )
        .map_err(io_err)?;
    }

    if args.test {
        let mut test = Invocation::new("ctest")
            .arg("--test-dir")
            .arg(build_dir.to_string_lossy().into_owned())
            .arg("--output-on-failure");
        if let Some(sel) = selection.as_ref().filter(|s| s.is_focused()) {
            writeln!(out, "{}", sel.test_banner()).map_err(io_err)?;
            if sel.tests.is_empty() {
                writeln!(out, "No ctest tests map to your diff; nothing to run.")
                    .map_err(io_err)?;
                return Ok(0);
            }
            test = test.arg("--tests-from-file").arg(
                affected::tests_file(&build_dir)
                    .to_string_lossy()
                    .into_owned(),
            );
        }
        return spawner.run(&test);
    }
    Ok(rc)
}

/// Build type a configure pins when `PULP_BUILD_TYPE` is unset. An unset
/// `CMAKE_BUILD_TYPE` under a single-config generator compiles with no
/// optimization and no `NDEBUG`, which makes a JS/GPU UI feel broken.
pub const DEFAULT_BUILD_TYPE: &str = "Release";

/// Inputs to [`configure_default_args`], gathered from the environment by the
/// caller so the decision itself stays a pure function.
#[derive(Debug, Default, Clone, Copy)]
pub struct ConfigureDefaults<'a> {
    /// Text of the build dir's `CMakeCache.txt`, or `None` for a fresh dir.
    pub existing_cache: Option<&'a str>,
    /// Whether `ninja` is usable for a fresh configure.
    pub ninja_available: bool,
    /// Value of `PULP_BUILD_TYPE`, if set.
    pub build_type_env: Option<&'a str>,
    /// `--examples` was passed.
    pub examples: bool,
    /// The project is the Pulp source checkout (not a standalone product).
    pub source_checkout: bool,
}

/// Value of `NAME:TYPE=value` in a `CMakeCache.txt`, if present.
#[must_use]
pub fn cmake_cache_value<'a>(cache: &'a str, name: &str) -> Option<&'a str> {
    cache.lines().find_map(|line| {
        let (key, value) = line.split_once('=')?;
        let (key_name, _ty) = key.split_once(':')?;
        (key_name == name).then_some(value.trim())
    })
}

/// Generator, build-type, and examples arguments for a `pulp build` configure.
///
/// - Generator: `-G Ninja` only for a fresh build dir. `CMake` refuses to switch
///   the generator of an existing cache; [`migrate_stale_build_dir`] moves a
///   Makefiles cache aside first so the dir configures as fresh.
/// - Build type: an explicit `PULP_BUILD_TYPE` always applies; otherwise
///   [`DEFAULT_BUILD_TYPE`] fills a fresh dir or a cache whose build type is
///   empty, and an existing non-empty build type is left alone.
/// - Examples (source checkout only): `--examples` turns them on; a fresh dev
///   configure turns them off. An existing cache keeps its setting.
/// - Dev build: a fresh configure, or a cache that never recorded the option,
///   gets `-DPULP_DEV_BUILD=ON` (the on-disk ui.js hot-reload path). A recorded
///   value is kept, so `-DPULP_DEV_BUILD=OFF` makes a build shippable.
#[must_use]
pub fn configure_default_args(inputs: &ConfigureDefaults<'_>) -> Vec<String> {
    let mut args = Vec::new();
    let fresh = inputs.existing_cache.is_none();
    if fresh && inputs.ninja_available {
        args.push("-G".to_owned());
        args.push("Ninja".to_owned());
    }
    let explicit = inputs.build_type_env.map(str::trim).filter(|v| !v.is_empty());
    let cached = inputs
        .existing_cache
        .and_then(|cache| cmake_cache_value(cache, "CMAKE_BUILD_TYPE"))
        .filter(|v| !v.is_empty());
    match (explicit, cached) {
        (Some(bt), _) => args.push(format!("-DCMAKE_BUILD_TYPE={bt}")),
        (None, None) => args.push(format!("-DCMAKE_BUILD_TYPE={DEFAULT_BUILD_TYPE}")),
        (None, Some(_)) => {}
    }
    if inputs.source_checkout {
        if inputs.examples {
            args.push("-DPULP_BUILD_EXAMPLES=ON".to_owned());
        } else if fresh {
            args.push("-DPULP_BUILD_EXAMPLES=OFF".to_owned());
        }
    }
    let dev_build_recorded = inputs
        .existing_cache
        .is_some_and(|cache| cmake_cache_value(cache, DEV_BUILD_CACHE_NAME).is_some());
    if !dev_build_recorded {
        args.push(format!("-D{DEV_BUILD_CACHE_NAME}=ON"));
    }
    args
}

/// CMake option that compiles development-only paths (the on-disk ui.js
/// hot-reload override) into a build; `pulp ship` refuses a build with it on.
pub const DEV_BUILD_CACHE_NAME: &str = "PULP_DEV_BUILD";

/// `CMake` option (and environment override) that links plug-in modules
/// against the development-only shared Pulp runtime
/// (`tools/cmake/PulpDevSharedUi.cmake`).
pub const DEV_SHARED_UI_OPTION: &str = "PULP_DEV_SHARED_UI";

/// Whether a command links plug-in modules against the development-only
/// shared runtime. `command_default` is the command's own choice (`pulp
/// build` wants it off unless `--dev-shared` is passed; `pulp dev` and `pulp
/// loop` on macOS want it on). A non-empty `PULP_DEV_SHARED_UI` environment
/// value overrides it. Mirrors `dev_shared_ui_wanted` in
/// `tools/cli/configure_defaults.hpp`.
#[must_use]
pub fn dev_shared_ui_wanted(command_default: bool, env: Option<&str>) -> bool {
    match env.map(str::trim).filter(|v| !v.is_empty()) {
        Some(value) => cache_flag_on(value),
        None => command_default,
    }
}

/// The `PULP_DEV_SHARED_UI` value a configure must set to get `wanted`, or
/// `None` when the existing cache already holds it. A fresh build dir, or a
/// cache without the entry, counts as off.
#[must_use]
pub fn dev_shared_ui_change(existing_cache: Option<&str>, wanted: bool) -> Option<bool> {
    let cached = existing_cache
        .and_then(|cache| cmake_cache_value(cache, DEV_SHARED_UI_OPTION))
        .is_some_and(cache_flag_on);
    (wanted != cached).then_some(wanted)
}

/// Opt-out that keeps an existing build dir's configuration as it is.
pub const KEEP_BUILD_CONFIG_ENV: &str = "PULP_KEEP_BUILD_CONFIG";

/// Where [`migrate_stale_build_dir`] moves an old cache and `CMakeFiles`.
pub const PRE_MIGRATION_DIR: &str = ".pulp-pre-migration";

fn is_multi_config_generator(generator: &str) -> bool {
    generator == "Xcode"
        || generator.starts_with("Visual Studio")
        || generator.ends_with("Multi-Config")
}

/// Whether a `CMake` boolean cache value is on.
pub(crate) fn cache_flag_on(value: &str) -> bool {
    matches!(value.to_ascii_uppercase().as_str(), "ON" | "1" | "TRUE" | "YES" | "Y")
}

/// Why an existing build dir is slower than the configuration `pulp build`
/// pins for a fresh one, as short labels (`"Unix Makefiles"`, `"Debug"`,
/// `"examples ON"`). Empty when the dir already matches, or when the cache is
/// not a real configure (no `CMAKE_GENERATOR`).
///
/// - Generator: a Makefiles generator when `ninja` is available. IDE
///   generators (Xcode, Visual Studio) are a deliberate choice and stay.
/// - Build type (single-config generators): an empty or `Debug` build type that
///   `PULP_BUILD_TYPE` does not ask for.
/// - Examples (source checkout only): examples ON without `--examples`.
#[must_use]
pub fn stale_build_config_reasons(inputs: &ConfigureDefaults<'_>) -> Vec<String> {
    let Some(cache) = inputs.existing_cache else {
        return Vec::new();
    };
    let Some(generator) = cmake_cache_value(cache, "CMAKE_GENERATOR") else {
        return Vec::new();
    };
    let mut reasons = Vec::new();
    if inputs.ninja_available && generator.contains("Makefiles") {
        reasons.push(generator.to_owned());
    }
    if !is_multi_config_generator(generator) {
        let cached = cmake_cache_value(cache, "CMAKE_BUILD_TYPE").unwrap_or("");
        let explicit = inputs.build_type_env.map(str::trim).filter(|v| !v.is_empty());
        let requested = explicit.is_some_and(|bt| bt.eq_ignore_ascii_case(cached));
        if (cached.is_empty() || cached.eq_ignore_ascii_case("Debug")) && !requested {
            reasons.push(if cached.is_empty() {
                "no build type".to_owned()
            } else {
                cached.to_owned()
            });
        }
    }
    if inputs.source_checkout
        && !inputs.examples
        && cmake_cache_value(cache, "PULP_BUILD_EXAMPLES").is_some_and(cache_flag_on)
    {
        reasons.push("examples ON".to_owned());
    }
    reasons
}

/// Moves a slow build dir's `CMakeCache.txt` and `CMakeFiles` into
/// [`PRE_MIGRATION_DIR`] so the next configure starts fresh with the pinned
/// defaults, and prints one line naming what changed. Returns whether it moved
/// anything. `PULP_KEEP_BUILD_CONFIG=1` keeps the old configuration.
///
/// An existing dir never switches generator in place (`CMake` refuses), and a
/// dir created by an older CLI keeps Makefiles, Debug and examples forever
/// unless something moves its cache aside.
pub fn migrate_stale_build_dir(
    build_dir: &Path,
    inputs: &ConfigureDefaults<'_>,
    out: &mut impl Write,
) -> Result<bool> {
    let reasons = stale_build_config_reasons(inputs);
    if reasons.is_empty() {
        return Ok(false);
    }
    let keep = std::env::var(KEEP_BUILD_CONFIG_ENV).unwrap_or_default();
    if !keep.trim().is_empty() && keep.trim() != "0" {
        return Ok(false);
    }
    let aside = build_dir.join(PRE_MIGRATION_DIR);
    if aside.exists() {
        std::fs::remove_dir_all(&aside).map_err(io_err)?;
    }
    std::fs::create_dir_all(&aside).map_err(io_err)?;
    for name in ["CMakeCache.txt", "CMakeFiles"] {
        let from = build_dir.join(name);
        if from.exists() {
            std::fs::rename(&from, aside.join(name)).map_err(io_err)?;
        }
    }
    writeln!(
        out,
        "Reconfiguring {} with the pulp defaults (was: {}); old cache moved to {} \
         ({KEEP_BUILD_CONFIG_ENV}=1 keeps a build dir as it is)",
        build_dir.display(),
        reasons.join(", "),
        aside.display()
    )
    .map_err(io_err)?;
    Ok(true)
}

/// The `pulp trace …` commands the traced-build epilogue points at, as argv
/// tails (everything after `pulp trace`). Held as data so a test can feed each
/// one through the real trace parser: a suggestion that does not parse is worse
/// than no suggestion, and prose in a `writeln!` cannot be checked by anything.
pub const TRACE_NEXT_COMMANDS: [&[&str]; 3] = [
    &["start"],
    &["stop"],
    &["query", "\"<sql>\"", "--trace", "<path>"],
];

fn render_trace_command(argv: &[&str]) -> String {
    format!("pulp trace {}", argv.join(" "))
}

/// The "you have a traced build, now collect a trace" epilogue.
///
/// Split out of the build path so the suggested commands are testable. The
/// whole point of the feature is that the next step is obvious.
pub fn trace_next_steps(build_dir: &str) -> String {
    let start = render_trace_command(TRACE_NEXT_COMMANDS[0]);
    let stop = render_trace_command(TRACE_NEXT_COMMANDS[1]);
    let query = render_trace_command(TRACE_NEXT_COMMANDS[2]);
    format!(
        "\nTraced build in {build_dir}\n\
         \x20 Capture:  {start}   (exercise the plug-in/app, then) {stop}\n\
         \x20 `{stop}` prints the .pftrace path; inspect it with\n\
         \x20           {query}\n\
         \x20 Development only — never ship a binary from {}.",
        crate::project::TRACE_BUILD_SUBDIR
    )
}

/// Build the platform bootstrap invocation used before the first configure of
/// a Pulp source checkout. The bootstrap owns dependency pins and links their
/// shared source cache into this worktree.
fn checkout_dependency_invocation(proj: &ActiveProject) -> Result<Invocation> {
    #[cfg(windows)]
    {
        let script = proj.root.join("setup.ps1");
        if !script.is_file() {
            return Err(CliError::Other(format!(
                "checkout dependency bootstrap not found at {}",
                script.display()
            )));
        }
        Ok(Invocation::new("powershell")
            .args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-File"])
            .arg(script.to_string_lossy().into_owned())
            .arg("--deps-only")
            .arg("--non-interactive")
            .cwd(&proj.root))
    }
    #[cfg(not(windows))]
    {
        let script = proj.root.join("setup.sh");
        if !script.is_file() {
            return Err(CliError::Other(format!(
                "checkout dependency bootstrap not found at {}",
                script.display()
            )));
        }
        Ok(Invocation::new("bash")
            .arg(script.to_string_lossy().into_owned())
            .arg("--deps-only")
            .arg("--non-interactive")
            .cwd(&proj.root))
    }
}

/// Build a web plugin format (`wam` or `wclap`) for the project.
///
/// `wam` configures with the Emscripten wrapper (`emcmake cmake`) into a
/// `build-wam/` dir; `wclap` configures plain `cmake` with the wasi-sdk
/// toolchain (`tools/cmake/wasi-toolchain.cmake`) into `build-wclap/`. Both then
/// run `cmake --build <dir>`. The build dir is reused if already configured.
///
/// # Errors
///
/// Returns [`CliError::BadUsage`] for an unknown format, and
/// [`CliError::Other`] when the wclap toolchain file cannot be located.
fn build_web<S: Spawner>(
    proj: &ActiveProject,
    fmt: &str,
    args: &BuildArgs,
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    let (build_subdir, configure): (&str, Invocation) = match fmt {
        "wam" => {
            let dir = proj.root.join("build-wam");
            // emcmake is the Emscripten wrapper around cmake; it injects the
            // Emscripten toolchain. It must be on PATH (source emsdk_env.sh).
            let cfg = Invocation::new("emcmake")
                .arg("cmake")
                .arg("-B")
                .arg(dir.to_string_lossy().into_owned())
                .arg("-S")
                .arg(proj.root.to_string_lossy().into_owned());
            ("build-wam", cfg)
        }
        "wclap" => {
            let dir = proj.root.join("build-wclap");
            let toolchain = proj.root.join("tools/cmake/wasi-toolchain.cmake");
            if !toolchain.exists() {
                return Err(CliError::Other(format!(
                    "wclap build needs the wasi-sdk toolchain at {}, which was not found. \
                     Build from a checkout that vendors tools/cmake/wasi-toolchain.cmake, \
                     or install the Pulp SDK.",
                    toolchain.display()
                )));
            }
            let cfg = Invocation::new("cmake")
                .arg("-B")
                .arg(dir.to_string_lossy().into_owned())
                .arg("-S")
                .arg(proj.root.to_string_lossy().into_owned())
                .arg(format!(
                    "-DCMAKE_TOOLCHAIN_FILE={}",
                    toolchain.to_string_lossy()
                ));
            ("build-wclap", cfg)
        }
        other => {
            return Err(CliError::BadUsage(format!(
                "unknown --format '{other}' (expected 'wam' or 'wclap')"
            )));
        }
    };

    let build_dir = proj.root.join(build_subdir);
    if reject_stale_cmake_context(proj, &build_dir, out)? {
        return Ok(1);
    }
    if !build_dir.join("CMakeCache.txt").exists() {
        writeln!(out, "Configuring {} ({fmt})", proj.root.display()).map_err(io_err)?;
        let rc = spawner.run(&configure)?;
        if rc != 0 {
            return Ok(rc);
        }
    }

    let build = build_parallelism::finish_build_command(
        Invocation::new("cmake")
            .arg("--build")
            .arg(build_dir.to_string_lossy().into_owned()),
        &args.passthrough,
    );
    spawner.run(&build)
}

/// Refuse to reuse a cache that CMake created for a different checkout.
///
/// Missing or malformed source metadata remains non-gating so old caches and
/// lightweight fixtures retain their existing behavior.  An explicit mismatch
/// is different: letting the build proceed would compile the other checkout's
/// generated graph while reporting success for the current one.
fn reject_stale_cmake_context(
    proj: &ActiveProject,
    build_dir: &Path,
    out: &mut impl Write,
) -> Result<bool> {
    let context = inspect_cmake_build_context(&proj.root, build_dir);
    if !matches!(context, CMakeBuildContext::Mismatch { .. }) {
        return Ok(false);
    }
    if let Some(message) = mismatch_message(&context) {
        writeln!(out, "Error: {message}").map_err(io_err)?;
    }
    Ok(true)
}

// ── test ─────────────────────────────────────────────────────────────

/// Run `pulp-rs test` with the system spawner.
///
/// # Errors
///
/// See [`test_with`].
pub fn test<S: Spawner>(
    cwd: &Path,
    extra: &[String],
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    let Some(proj) = project::resolve(cwd) else {
        return Err(CliError::Other(
            "not in a Pulp project directory".to_owned(),
        ));
    };
    test_with(&proj, extra, spawner, out)
}

/// Run `pulp-rs test` against a resolved project.
///
/// If `build/CMakeCache.txt` is missing or a source checkout's dependency
/// contract is stale, a build is kicked off first (matching `cmd_test.cpp`).
/// Any extra args on the command line pass through to `ctest` verbatim.
///
/// # Errors
///
/// [`CliError::Other`] on spawn failure.
pub fn test_with<S: Spawner>(
    proj: &ActiveProject,
    extra: &[String],
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    if reject_stale_cmake_context(proj, &proj.build_dir, out)? {
        return Ok(1);
    }
    if !proj.is_configured() || (!proj.standalone && !proj.checkout_dependencies_enabled()) {
        writeln!(
            out,
            "Build configuration missing or stale, building first..."
        )
        .map_err(io_err)?;
        let rc = build_with(proj, &BuildArgs::default(), spawner, out)?;
        if rc != 0 {
            return Ok(rc);
        }
    }
    let all = extra.iter().any(|a| a == "--all");
    let ctest_args: Vec<String> = extra.iter().filter(|a| *a != "--all").cloned().collect();
    let mut inv = Invocation::new("ctest")
        .arg("--test-dir")
        .arg(proj.build_dir.to_string_lossy().into_owned())
        .arg("--output-on-failure");
    for a in &ctest_args {
        inv = inv.arg(a.clone());
    }
    if affected::test_enabled(proj, all, &ctest_args) {
        affected::ensure_query(&proj.build_dir)?;
        match affected::select(proj, &proj.build_dir, spawner, out)? {
            Some(sel) if sel.is_focused() => {
                writeln!(out, "{}", sel.test_banner()).map_err(io_err)?;
                if sel.tests.is_empty() {
                    writeln!(out, "No ctest tests map to your diff; nothing to run.")
                        .map_err(io_err)?;
                    return Ok(0);
                }
                inv = inv.arg("--tests-from-file").arg(
                    affected::tests_file(&proj.build_dir)
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            Some(sel) => {
                writeln!(out, "FULL: running all tests ({})", sel.reason).map_err(io_err)?;
            }
            None => {
                writeln!(
                    out,
                    "FULL: running all tests (affected-test selection unavailable)"
                )
                .map_err(io_err)?;
            }
        }
    }
    spawner.run(&inv)
}

// ── run ──────────────────────────────────────────────────────────────

/// Flag surface for `pulp-rs run`. As of #914 this is the canonical
/// parsed form — a re-export of the dependency-free parser in
/// [`crate::cmd::run_parse::RunOptions`] so callers can construct it
/// from either side without duplicating fields.
pub type RunArgs = crate::cmd::run_parse::RunOptions;

/// Parse `pulp-rs run` flags. Thin wrapper over
/// [`crate::cmd::run_parse::parse_run_options`] so existing call sites
/// (main.rs, tests) keep working while the new flag surface is
/// available everywhere through the same struct.
#[must_use]
pub fn parse_run_args(args: &[String]) -> RunArgs {
    crate::cmd::run_parse::parse_run_options(args)
}

/// Locate a standalone binary under the project's build dir.
///
/// Search roots:
/// - `build/bin/`  for standalone product projects.
/// - `build/examples/*/`, then `build/bin/`, for in-repo examples.
///
/// When `target` is `Some`, the filename must match stem-or-full.
/// When `None`, the first executable regular file that passes
/// heuristic filters (no "-test", no "cmake", no `.` in name) wins.
///
/// On macOS, if the directory scan yields nothing AND no target was
/// named, the search falls back to `<build>/*.app/Contents/MacOS/*`
/// and `<app_search_root>/*.app/Contents/MacOS/*` — matching the C++
/// `find_app_bundle` path in `cmd_run.cpp`.
#[must_use]
pub fn find_run_binary(proj: &ActiveProject, target: Option<&str>) -> Option<PathBuf> {
    let roots: Vec<PathBuf> = if proj.standalone {
        vec![proj.build_dir.join("bin")]
    } else {
        vec![proj.build_dir.join("examples"), proj.build_dir.join("bin")]
    };

    for root in &roots {
        if !root.exists() {
            continue;
        }
        if proj.standalone {
            if let Some(p) = scan_dir_for_binary(root, target) {
                return Some(p);
            }
        } else {
            // Two levels deep for examples: `build/examples/<name>/<binary>`.
            let Ok(rd) = std::fs::read_dir(root) else {
                continue;
            };
            for entry in rd.flatten() {
                if !entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                    continue;
                }
                if let Some(p) = scan_dir_for_binary(&entry.path(), target) {
                    return Some(p);
                }
            }
        }
    }

    // Only the no-target auto-pick path falls through to the .app
    // bundle search on macOS — a named target never matches a bundle
    // name (C++ behavior).
    #[cfg(target_os = "macos")]
    if target.is_none() {
        if let Some(p) = find_app_bundle(&proj.build_dir) {
            return Some(p);
        }
        let app_search_root = if proj.standalone {
            proj.build_dir.join("bin")
        } else {
            proj.build_dir.join("examples")
        };
        if let Some(p) = find_app_bundle(&app_search_root) {
            return Some(p);
        }
    }

    None
}

/// macOS-only: find `<search_dir>/*.app/Contents/MacOS/<binary>` where
/// `<binary>` is the first executable regular file.
#[cfg(any(target_os = "macos", test))]
fn find_app_bundle(search_dir: &Path) -> Option<PathBuf> {
    let rd = std::fs::read_dir(search_dir).ok()?;
    for entry in rd.flatten() {
        if !entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
            continue;
        }
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        if !name_str.ends_with(".app") {
            continue;
        }
        let macos_dir = entry.path().join("Contents").join("MacOS");
        if !macos_dir.is_dir() {
            continue;
        }
        let Ok(inner) = std::fs::read_dir(&macos_dir) else {
            continue;
        };
        for exec in inner.flatten() {
            let p = exec.path();
            if p.is_file() && is_executable(&p) {
                return Some(p);
            }
        }
    }
    None
}

fn scan_dir_for_binary(dir: &Path, target: Option<&str>) -> Option<PathBuf> {
    let Ok(rd) = std::fs::read_dir(dir) else {
        return None;
    };
    for entry in rd.flatten() {
        let path = entry.path();
        if !path.is_file() {
            continue;
        }
        let Some(fname) = path.file_name().and_then(|s| s.to_str()) else {
            continue;
        };
        if !is_executable(&path) {
            continue;
        }
        if let Some(t) = target {
            let stem = path.file_stem().and_then(|s| s.to_str()).unwrap_or("");
            if fname != t && stem != t {
                continue;
            }
            return Some(path);
        }
        if fname.contains("-test") || fname.contains("cmake") {
            continue;
        }
        if fname.contains('.') {
            continue;
        }
        return Some(path);
    }
    None
}

#[cfg(unix)]
fn is_executable(p: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    p.metadata()
        .map(|m| m.permissions().mode() & 0o111 != 0)
        .unwrap_or(false)
}

#[cfg(not(unix))]
fn is_executable(p: &Path) -> bool {
    // Windows doesn't carry an exec bit; accept any `.exe` or any
    // regular file (matches the Windows branch of the C++ search).
    p.extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case("exe"))
        || p.is_file()
}

/// Run `pulp-rs run` — find the binary, spawn it with args.
///
/// # Errors
///
/// [`CliError::Other`] when the project isn't configured, the binary
/// can't be found, or the child fails to spawn. Returns `2` (without
/// raising) for parse-level errors (`--screenshot` missing path, etc.)
/// to match the C++ `cmd_run` exit-2 contract.
pub fn run_cmd<S: Spawner>(
    cwd: &Path,
    args: &RunArgs,
    spawner: &S,
    out: &mut impl Write,
) -> Result<i32> {
    use crate::cmd::run_parse::assemble_launch_args;

    // RunArgs IS the parsed RunOptions now, so just clone (cheap —
    // small struct) so we can fill the default screenshot path
    // without mutating the caller's copy.
    let mut opts = args.clone();

    if !opts.error.is_empty() {
        writeln!(out, "Error: {}", opts.error).map_err(io_err)?;
        return Ok(2);
    }
    if opts.help {
        write_run_help(out)?;
        return Ok(0);
    }

    let Some(proj) = project::resolve(cwd) else {
        return Err(CliError::Other(
            "not in a Pulp project directory".to_owned(),
        ));
    };
    if !proj.is_configured() {
        return Err(CliError::Other(
            "project not built yet. Run `pulp build` first.".to_owned(),
        ));
    }
    let target_arg = if opts.target_name.is_empty() {
        None
    } else {
        Some(opts.target_name.as_str())
    };
    let Some(binary) = find_run_binary(&proj, target_arg) else {
        return Err(CliError::Other(format!(
            "could not find a standalone binary under {}",
            proj.build_dir.display()
        )));
    };

    // Default screenshot path so `pulp run --headless` still produces
    // an artifact in CI without an explicit path. JSON-only audio probe
    // and scope runs are already artifact-producing, so mirror the C++
    // path and do not force an extra PNG for those modes.
    if opts.headless
        && opts.screenshot_path.is_empty()
        && opts.audio_probe_json_path.is_empty()
        && opts.audio_scope_json_path.is_empty()
        && opts.audio_capture_wav_path.is_empty()
    {
        let base = if opts.target_name.is_empty() {
            "pulp-run".to_owned()
        } else {
            opts.target_name.clone()
        };
        let path = proj.build_dir.join(format!("{base}.png"));
        opts.screenshot_path = path.to_string_lossy().into_owned();
    }

    write_live_audio_notice(out, &opts)?;

    let name = binary
        .file_name()
        .map(|s| s.to_string_lossy().into_owned())
        .unwrap_or_default();
    if opts.headless {
        if opts.screenshot_path.is_empty() {
            writeln!(out, "Launching {name} (headless)").map_err(io_err)?;
        } else {
            writeln!(
                out,
                "Launching {name} (headless) \u{2192} {}",
                opts.screenshot_path
            )
            .map_err(io_err)?;
        }
    } else {
        writeln!(out, "Launching {name}...").map_err(io_err)?;
    }

    // --watch isn't ported yet on the Rust side. Same graceful-
    // degradation pattern as `pulp dev --watch`: tell the user, run
    // once, and let the fallthrough delegate handle the live loop
    // when pulp-cpp is on PATH (post-swap layout).
    if opts.watch {
        writeln!(
            out,
            "Note: pulp-rs run --watch is not ported yet \u{2014} running once. \
             Use the C++ delegate (pulp-cpp run --watch) for the live loop."
        )
        .map_err(io_err)?;
    }

    let mut inv = apply_run_env(
        Invocation::new(binary.to_string_lossy().into_owned()),
        &opts,
    );
    for a in assemble_launch_args(&opts) {
        inv = inv.arg(a);
    }
    spawner.run(&inv)
}

fn env_disables_notice(name: &str) -> bool {
    let Some(raw) = std::env::var_os(name) else {
        return false;
    };
    let value = raw.to_string_lossy().to_ascii_lowercase();
    matches!(value.as_str(), "0" | "false" | "off" | "no")
}

fn write_live_audio_notice(out: &mut impl Write, opts: &RunArgs) -> Result<()> {
    const AUDIO_NOTICE_ENV: &str = "PULP_RUN_AUDIO_NOTICE";
    if env_disables_notice(AUDIO_NOTICE_ENV) {
        return Ok(());
    }

    write!(
        out,
        "Notice: launching a standalone may activate the system audio output"
    )
    .map_err(io_err)?;
    if opts.headless {
        write!(out, "; headless hides UI but does not guarantee silence").map_err(io_err)?;
    }
    writeln!(
        out,
        ". Use Audio Doctor/HeadlessHost for no-speaker offline checks. Set {AUDIO_NOTICE_ENV}=0 to hide this notice."
    )
    .map_err(io_err)
}

fn apply_run_env(mut inv: Invocation, opts: &RunArgs) -> Invocation {
    for (key, value) in crate::cmd::run_parse::assemble_launch_env(opts) {
        inv = inv.env(key, value);
    }
    inv
}

fn write_run_help(out: &mut impl Write) -> Result<()> {
    writeln!(
        out,
        "pulp run — launch a standalone Pulp application\n\n\
         Usage: pulp run [target] [--headless] [--screenshot <file>] [--frames <n>]\n\
                [--watch]\n\
                [--audio-inspector] [--audio-probe-json <file>]\n\
                [--audio-scope-json <file>] [--audio-scope-window <n>]\n\
                [--audio-scope-trigger <mode>] [--audio-scope-channel <n>]\n\
                [--audio-capture-wav <file>] [--audio-capture-frames <n>] [-- args...]\n\n\
         If no target is specified, finds the first standalone binary in the\n\
         active project build. Arguments after `--` are passed to the launched\n\
         application.\n\n\
         Options:\n  \
         --headless              Run without a window; render offscreen.\n                          \
         (Forwarded as --headless and PULP_HEADLESS=1.)\n  \
         --screenshot <file>     Save a PNG screenshot to <file> after rendering.\n                          \
         (Forwarded as --screenshot <file> and\n                          \
         PULP_SCREENSHOT=<file>. Implies --headless.)\n  \
         --frames <n>            Number of frames to render before screenshot.\n                          \
         Default 1. (Forwarded as --frames <n> and\n                          \
         PULP_FRAMES=<n>.)\n  \
         --watch                 Re-launch the binary on source changes.\n                          \
         Composes with --headless / --screenshot.\n  \
         --audio-inspector       Open the live Audio Inspector window.\n                          \
         (Forwarded as --audio-inspector and PULP_AUDIO_INSPECTOR=1.)\n  \
         --audio-probe-json <file>\n                          \
         Write live probe metrics as JSON, then exit. Implies --headless.\n  \
         --audio-scope-json <file>\n                          \
         Write live Audio Scope JSON, then exit. Use --audio-scope-window,\n                          \
         --audio-scope-trigger, and --audio-scope-channel to control acquisition.\n  \
         --audio-capture-wav <file>\n                          \
         Capture the live output to a WAV file after rendering, then exit.\n                          \
         Use --audio-capture-frames <n> to set the ring window.\n  \
         PULP_RUN_AUDIO_NOTICE=0\n                          \
         Suppress the pre-launch notice that the standalone may activate\n                          \
         system audio output.\n  \
         -h, --help              Show this help and exit.\n"
    )
    .map_err(io_err)
}

// ── clean ────────────────────────────────────────────────────────────

/// Remove `<root>/build`. Reports removal or `Nothing to clean.`.
///
/// # Errors
///
/// [`CliError::Io`] on remove failure.
pub fn clean(cwd: &Path, out: &mut impl Write) -> Result<()> {
    let Some(proj) = project::resolve(cwd) else {
        return Err(CliError::Other(
            "not in a Pulp project directory".to_owned(),
        ));
    };
    if proj.build_dir.exists() {
        writeln!(out, "Removing build directory...").map_err(io_err)?;
        std::fs::remove_dir_all(&proj.build_dir).map_err(|e| CliError::io(&proj.build_dir, e))?;
        writeln!(out, "Clean.").map_err(io_err)?;
    } else {
        writeln!(out, "Nothing to clean.").map_err(io_err)?;
    }
    Ok(())
}

// ── status ───────────────────────────────────────────────────────────

/// Print a full project-status summary through the installed C++ delegate when
/// available. The delegate owns the canonical observational control-health
/// probe; the Rust implementation remains the fallback for Rust-only builds.
///
/// The `git` branch/commit lines shell out through a test-friendly
/// captor so tests can pin deterministic output.
///
/// # Errors
///
/// [`CliError::Other`] when no project root is found.
pub fn status(cwd: &Path, out: &mut impl Write) -> Result<()> {
    let argv = vec!["status".to_owned()];
    match crate::fallthrough::delegate(&argv)? {
        crate::fallthrough::Outcome::Delegated(0) => Ok(()),
        crate::fallthrough::Outcome::Delegated(rc) => {
            Err(CliError::Other(format!("pulp-cpp status exited {rc}")))
        }
        crate::fallthrough::Outcome::Disabled | crate::fallthrough::Outcome::NotFound => {
            status_with(cwd, &SystemGitProbe, out)
        }
    }
}

/// Read branch + last commit line. Returns `None` when the probe
/// fails (e.g. not inside a git working tree).
pub trait GitProbe {
    /// Result of a git probe: branch name + one-line commit summary,
    /// each optional.
    fn probe(&self, cwd: &Path) -> (Option<String>, Option<String>);
}

/// Default probe — shells to `git` via `std::process::Command`.
pub struct SystemGitProbe;

impl GitProbe for SystemGitProbe {
    fn probe(&self, cwd: &Path) -> (Option<String>, Option<String>) {
        let branch = run_git(cwd, &["branch", "--show-current"]);
        let commit = run_git(cwd, &["log", "--oneline", "-1"]);
        (branch, commit)
    }
}

fn run_git(cwd: &Path, args: &[&str]) -> Option<String> {
    use std::process::{Command, Stdio};
    let out = Command::new("git")
        .arg("-C")
        .arg(cwd)
        .args(args)
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let s = String::from_utf8(out.stdout).ok()?;
    let trimmed = s.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_owned())
    }
}

/// Status with an explicit git probe — the entry point used by tests
/// so the subprocess doesn't leak into unit coverage.
///
/// # Errors
///
/// [`CliError::Other`] when no project root is found.
pub fn status_with<G: GitProbe>(cwd: &Path, git: &G, out: &mut impl Write) -> Result<()> {
    let Some(proj) = project::resolve(cwd) else {
        return Err(CliError::Other(
            "not in a Pulp project directory".to_owned(),
        ));
    };

    writeln!(out, "Pulp Project Status").map_err(io_err)?;
    writeln!(out, "====================").map_err(io_err)?;
    writeln!(out, "Root: {}", proj.root.display()).map_err(io_err)?;

    if proj.standalone {
        writeln!(out, "Mode: sdk mode").map_err(io_err)?;
        writeln!(
            out,
            "Mode detail: external project using an installed Pulp SDK artifact"
        )
        .map_err(io_err)?;
    } else {
        writeln!(out, "Mode: source-tree mode").map_err(io_err)?;
        writeln!(
            out,
            "Mode detail: repo/examples build against the current checkout"
        )
        .map_err(io_err)?;
    }

    let (branch, commit) = git.probe(&proj.root);
    if let Some(b) = branch.as_deref() {
        writeln!(out, "Branch: {b}").map_err(io_err)?;
    }
    if let Some(c) = commit.as_deref() {
        writeln!(out, "Commit: {c}").map_err(io_err)?;
    }

    writeln!(
        out,
        "Build: {}",
        if proj.is_configured() {
            "configured"
        } else {
            "not configured (run `pulp build`)"
        }
    )
    .map_err(io_err)?;

    if proj.tracing_compiled_in() {
        writeln!(
            out,
            "⚠ Perfetto tracing is COMPILED IN this build (dev only) — do NOT ship; \
             reconfigure with -DPULP_TRACING=OFF to disable."
        )
        .map_err(io_err)?;
    }

    // Answer "can I get a trace out of this tree?" without making anyone read a
    // CMake cache. Report the separate traced tree, and when there is none, the
    // one command that creates it.
    writeln!(
        out,
        "Tracing: {}",
        if proj.trace_build_configured() {
            "available (build-trace/ configured with PULP_TRACING=ON)"
        } else if proj.tracing_compiled_in() {
            "available (build/ configured with PULP_TRACING=ON)"
        } else {
            "not built (run `pulp build --trace`)"
        }
    )
    .map_err(io_err)?;

    write_pr_workflow_status(&proj, out)?;
    write_import_design_default_status(out)?;

    if proj.standalone {
        write_standalone_sdk_detail(&proj, out)?;
    } else {
        write_source_tree_counts(&proj, out)?;
        write_plugin_format_availability(&proj, out)?;
    }
    Ok(())
}

fn write_pr_workflow_status(proj: &ActiveProject, out: &mut impl Write) -> Result<()> {
    let workflow = crate::config::effective_pr_workflow();
    if let Some(error) = workflow.error {
        writeln!(out, "PR workflow: invalid ({})", workflow.source).map_err(io_err)?;
        writeln!(out, "PR workflow detail: {error}").map_err(io_err)?;
        return Ok(());
    }

    if proj.standalone {
        writeln!(
            out,
            "PR workflow: project-owned (Pulp source ship flow not active)"
        )
        .map_err(io_err)?;
        return Ok(());
    }

    writeln!(
        out,
        "PR workflow: {} ({})",
        workflow.workflow, workflow.source
    )
    .map_err(io_err)?;

    match workflow.workflow.as_str() {
        "shipyard" => write_shipyard_status(&proj.root, out),
        "github" => write_github_workflow_status(out),
        "manual" => {
            writeln!(
                out,
                "PR automation: manual (no push or PR creation by `pulp pr`)"
            )
            .map_err(io_err)?;
            writeln!(out, "Shipyard tracking: disabled by pr.workflow=manual").map_err(io_err)
        }
        _ => Ok(()),
    }
}

fn write_shipyard_status(root: &Path, out: &mut impl Write) -> Result<()> {
    let shipyard = crate::proc::which("shipyard");
    let pinned = crate::cmd::pr::read_pinned_shipyard_version(root);

    let Some(shipyard) = shipyard else {
        writeln!(
            out,
            "Shipyard: missing (run `./tools/install-shipyard.sh` in this checkout)"
        )
        .map_err(io_err)?;
        if let Some(pinned) = pinned {
            writeln!(out, "Shipyard pinned: {pinned}").map_err(io_err)?;
        }
        return Ok(());
    };

    write!(out, "Shipyard: {}", shipyard.display()).map_err(io_err)?;
    let actual = capture_shipyard_version(&shipyard);
    if let Some(actual) = actual.as_ref() {
        write!(out, " ({actual})").map_err(io_err)?;
    }
    if let Some(pinned) = pinned.as_ref() {
        write!(out, " pinned {pinned}").map_err(io_err)?;
        if actual
            .as_ref()
            .is_some_and(|a| !super::pr::pin_accepts(pinned, a))
        {
            write!(out, " [pin mismatch]").map_err(io_err)?;
        }
    }
    writeln!(out).map_err(io_err)?;
    Ok(())
}

fn write_github_workflow_status(out: &mut impl Write) -> Result<()> {
    if let Some(gh) = crate::proc::which("gh") {
        writeln!(out, "GitHub CLI: {}", gh.display()).map_err(io_err)?;
    } else {
        writeln!(
            out,
            "GitHub CLI: missing (`gh` required for github workflow)"
        )
        .map_err(io_err)?;
    }
    writeln!(out, "Shipyard tracking: disabled by pr.workflow=github").map_err(io_err)
}

fn capture_shipyard_version(shipyard_bin: &Path) -> Option<String> {
    use std::process::{Command, Stdio};

    let output = Command::new(shipyard_bin)
        .arg("--version")
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .output()
        .ok()?;
    let stdout = String::from_utf8_lossy(&output.stdout);
    let stderr = String::from_utf8_lossy(&output.stderr);
    parse_shipyard_version_output(if stdout.trim().is_empty() {
        stderr.trim()
    } else {
        stdout.trim()
    })
}

fn parse_shipyard_version_output(output: &str) -> Option<String> {
    let cleaned: String = output
        .chars()
        .map(|c| if matches!(c, ',' | '(' | ')') { ' ' } else { c })
        .collect();
    for raw in cleaned.split_whitespace() {
        let token = raw.trim_end_matches([',', ';', ':']);
        let check = token.strip_prefix('v').unwrap_or(token);
        let first = check.chars().next()?;
        if !first.is_ascii_digit() || !check.contains('.') {
            continue;
        }
        return Some(if token.starts_with('v') {
            token.to_owned()
        } else {
            format!("v{token}")
        });
    }
    None
}

fn write_import_design_default_status(out: &mut impl Write) -> Result<()> {
    let defaults = crate::config::effective_import_design_defaults();
    if let Some(error) = defaults.error {
        writeln!(out, "Import design defaults: invalid ({error})").map_err(io_err)?;
        return Ok(());
    }
    writeln!(
        out,
        "Import design defaults: --mode {} ({}), --emit {} ({})",
        defaults.mode, defaults.mode_source, defaults.emit, defaults.emit_source
    )
    .map_err(io_err)?;
    Ok(())
}

fn write_standalone_sdk_detail(proj: &ActiveProject, out: &mut impl Write) -> Result<()> {
    let toml = crate::parse::PulpToml::read(&proj.root);
    let version = toml.as_ref().and_then(|t| t.sdk_version()).map_or_else(
        || crate::version_info::collect(&proj.root).cli.raw,
        str::to_owned,
    );
    writeln!(out, "SDK version: {version}").map_err(io_err)?;

    let sdk_path = toml.as_ref().and_then(|t| t.sdk_path()).unwrap_or("");
    if !sdk_path.is_empty() {
        let ready = std::path::Path::new(sdk_path)
            .join("lib/cmake/Pulp/PulpConfig.cmake")
            .exists();
        writeln!(
            out,
            "SDK path: {} ({})",
            sdk_path,
            if ready { "ready" } else { "missing" }
        )
        .map_err(io_err)?;
    } else if let Some(home) = crate::config::pulp_home() {
        let local = home.join("sdk-local").join(&version);
        let downloaded = home.join("sdk").join(&version);
        if local.exists() {
            writeln!(out, "SDK local cache: {}", local.display()).map_err(io_err)?;
        } else if downloaded.exists() {
            writeln!(out, "SDK download cache: {}", downloaded.display()).map_err(io_err)?;
        }
    }

    let checkout = toml.as_ref().and_then(|t| t.sdk_checkout()).unwrap_or("");
    if !checkout.is_empty() {
        let ready = std::path::Path::new(checkout).join("setup.sh").exists();
        writeln!(
            out,
            "SDK checkout: {} ({})",
            checkout,
            if ready { "ready" } else { "missing" }
        )
        .map_err(io_err)?;
    }
    Ok(())
}

fn write_source_tree_counts(proj: &ActiveProject, out: &mut impl Write) -> Result<()> {
    let core_dir = proj.root.join("core");
    let (cpp, hpp) = count_sources(&core_dir);
    let tests = count_tests(&proj.root.join("test"));
    writeln!(out, "Source files: {cpp} impl, {hpp} headers").map_err(io_err)?;
    writeln!(out, "Test files: {tests}").map_err(io_err)?;

    let examples_dir = proj.root.join("examples");
    let mut example_count = 0;
    if examples_dir.exists() {
        if let Ok(rd) = std::fs::read_dir(&examples_dir) {
            for entry in rd.flatten() {
                if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                    example_count += 1;
                }
            }
        }
    }
    writeln!(out, "Examples: {example_count}").map_err(io_err)?;
    Ok(())
}

fn count_sources(root: &Path) -> (u32, u32) {
    let mut cpp = 0;
    let mut hpp = 0;
    walk_extensions(root, &mut |ext| match ext {
        "cpp" | "mm" => cpp += 1,
        "hpp" | "h" => hpp += 1,
        _ => {}
    });
    (cpp, hpp)
}

fn count_tests(test_dir: &Path) -> u32 {
    let Ok(rd) = std::fs::read_dir(test_dir) else {
        return 0;
    };
    let mut n = 0;
    for entry in rd.flatten() {
        if entry
            .path()
            .extension()
            .and_then(|e| e.to_str())
            .is_some_and(|e| e == "cpp")
        {
            n += 1;
        }
    }
    n
}

fn walk_extensions(root: &Path, visit: &mut impl FnMut(&str)) {
    let Ok(rd) = std::fs::read_dir(root) else {
        return;
    };
    for entry in rd.flatten() {
        let Ok(ft) = entry.file_type() else { continue };
        let path = entry.path();
        if ft.is_dir() {
            walk_extensions(&path, visit);
        } else if let Some(ext) = path.extension().and_then(|e| e.to_str()) {
            visit(ext);
        }
    }
}

fn write_plugin_format_availability(proj: &ActiveProject, out: &mut impl Write) -> Result<()> {
    writeln!(out, "\nPlugin Formats:").map_err(io_err)?;
    let vst3 = proj.root.join("external/vst3sdk").exists();
    writeln!(
        out,
        "  VST3: {}",
        if vst3 { "available" } else { "SDK not found" }
    )
    .map_err(io_err)?;
    let au = proj.root.join("external/AudioUnitSDK").exists();
    writeln!(
        out,
        "  AU:   {}",
        if au { "available" } else { "SDK not found" }
    )
    .map_err(io_err)?;
    writeln!(out, "  CLAP: available (fetched via CMake)").map_err(io_err)?;
    if aax_sdk::supported_on_host() {
        match aax_sdk::find_root() {
            Some(root) => writeln!(
                out,
                "  AAX:  optional SDK found at {}",
                root.display()
            )
            .map_err(io_err)?,
            None => writeln!(
                out,
                "  AAX:  optional (set PULP_AAX_SDK_DIR after downloading the Avid SDK from https://developer.avid.com/aax/)"
            )
            .map_err(io_err)?,
        }
    } else {
        writeln!(out, "  AAX:  unsupported on Linux/Ubuntu").map_err(io_err)?;
    }
    Ok(())
}

// ── cache ────────────────────────────────────────────────────────────

/// Subcommands under `pulp-rs cache`.
#[derive(Debug, Clone)]
pub enum CacheSub {
    /// Usage blurb.
    Help,
    /// Show the cache inventory.
    Status,
    /// Clear the cache directory.
    Clean,
    /// Fetch an asset (not ported — requires network + platform detection).
    Fetch(String),
}

/// Parse `pulp-rs cache` subcommands.
///
/// # Errors
///
/// Returns [`CliError::UnknownSubcommand`] for any unrecognised
/// keyword and [`CliError::BadUsage`] for extra positional args.
pub fn parse_cache_sub(args: &[String]) -> Result<CacheSub> {
    match args.first().map(String::as_str) {
        None => Ok(CacheSub::Help),
        Some("help" | "--help" | "-h") => {
            if let Some(extra) = args.get(1) {
                return Err(CliError::BadUsage(format!(
                    "Unexpected cache help argument: {extra}"
                )));
            }
            Ok(CacheSub::Help)
        }
        Some("status") => {
            if let Some(extra) = args.get(1) {
                return Err(CliError::BadUsage(format!(
                    "Unexpected cache status argument: {extra}"
                )));
            }
            Ok(CacheSub::Status)
        }
        Some("clean") => {
            if let Some(extra) = args.get(1) {
                return Err(CliError::BadUsage(format!(
                    "Unexpected cache clean argument: {extra}"
                )));
            }
            Ok(CacheSub::Clean)
        }
        Some("fetch") => {
            if let Some(extra) = args.get(2) {
                return Err(CliError::BadUsage(format!(
                    "Unexpected cache fetch argument: {extra}"
                )));
            }
            let asset = args.get(1).cloned().unwrap_or_default();
            Ok(CacheSub::Fetch(asset))
        }
        _ => Err(CliError::UnknownSubcommand),
    }
}

/// Run `pulp-rs cache …` against the ambient `$PULP_HOME`.
///
/// # Errors
///
/// [`CliError::Other`] when the home dir can't be resolved or a
/// fetch is requested and cannot be delegated.
pub fn cache(sub: &CacheSub, json: bool, out: &mut impl Write) -> Result<()> {
    let home = pulp_home().ok_or_else(|| {
        CliError::Other(
            "could not determine Pulp home directory (set $PULP_HOME or $HOME)".to_owned(),
        )
    })?;
    cache_with_home(sub, &home, json, out)
}

/// Same as [`cache`] but takes an explicit home directory.
///
/// # Errors
///
/// See [`cache`].
pub fn cache_with_home(
    sub: &CacheSub,
    home: &Path,
    json: bool,
    out: &mut impl Write,
) -> Result<()> {
    match sub {
        CacheSub::Help => {
            writeln!(
                out,
                "pulp-rs cache — manage the Pulp SDK and asset cache ({})",
                home.display()
            )
            .map_err(io_err)?;
            writeln!(out, "\nSubcommands:").map_err(io_err)?;
            writeln!(out, "  status           Show cache contents").map_err(io_err)?;
            writeln!(out, "  clean            Remove all cached assets").map_err(io_err)?;
            writeln!(
                out,
                "  fetch <asset>    (Not ported; use the C++ `pulp cache fetch`)"
            )
            .map_err(io_err)?;
            Ok(())
        }
        CacheSub::Status => do_cache_status(home, json, out),
        CacheSub::Clean => do_cache_clean(home, json, out),
        CacheSub::Fetch(_) => {
            // Delegate to pulp-cpp; fall back to the stub message
            // when the C++ binary is unavailable.
            let cpp_argv = crate::fallthrough::current_argv_tail();
            let stub_msg = "pulp-rs cache fetch: download + platform detect not ported; \
                            install pulp-cpp to enable.";
            let _ = writeln!(out); // keep stdout clean before stderr stub
            let _rc = crate::fallthrough::delegate_or_stub(&cpp_argv, stub_msg)?;
            Ok(())
        }
    }
}

/// Bytes in the regular files below `dir`, following no symlinked
/// directory. An entry that cannot be read counts as zero.
fn dir_bytes(dir: &Path) -> u64 {
    let Ok(rd) = std::fs::read_dir(dir) else {
        return 0;
    };
    rd.flatten()
        .map(|e| match e.file_type() {
            Ok(t) if t.is_dir() => dir_bytes(&e.path()),
            Ok(t) if t.is_file() => e.metadata().map(|m| m.len()).unwrap_or(0),
            _ => 0,
        })
        .sum()
}

fn do_cache_status(home: &Path, json: bool, out: &mut impl Write) -> Result<()> {
    let cache_dir = home.join("cache");
    // Other tools keep directories here too (the browser-capture probe's
    // `browser-probe/`); one is listed with the bytes of the files below it,
    // as the C++ CLI lists it, so the totals agree.
    let mut assets: Vec<(String, u64)> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(&cache_dir) {
        for e in rd.flatten() {
            let Ok(md) = e.metadata() else { continue };
            let name = e.file_name().to_string_lossy().into_owned();
            if md.is_file() {
                assets.push((name, md.len()));
            } else if md.is_dir() {
                assets.push((format!("{name}/"), dir_bytes(&e.path())));
            }
        }
    }
    assets.sort_by(|a, b| a.0.cmp(&b.0));

    let sdk_entries = super::sdk::list_entries(home);

    if json {
        let body = json!({
            "home": home.to_string_lossy(),
            "sdks": sdk_entries.iter().map(|e| json!({
                "version": e.version,
                "kind": e.kind,
                "platform": e.platform,
            })).collect::<Vec<_>>(),
            "assets": assets.iter().map(|(name, bytes)| json!({
                "name": name,
                "bytes": bytes,
            })).collect::<Vec<_>>(),
        });
        let s = serde_json::to_string_pretty(&body).unwrap_or_default();
        writeln!(out, "{s}").map_err(io_err)?;
        return Ok(());
    }

    writeln!(out, "Pulp Cache").map_err(io_err)?;
    writeln!(out, "==========\n").map_err(io_err)?;
    writeln!(out, "Location: {}\n", home.display()).map_err(io_err)?;
    if sdk_entries.is_empty() {
        writeln!(out, "SDKs: none cached").map_err(io_err)?;
    } else {
        writeln!(out, "SDKs:").map_err(io_err)?;
        for e in sdk_entries {
            writeln!(out, "  v{}", e.version).map_err(io_err)?;
        }
    }
    writeln!(out).map_err(io_err)?;
    if assets.is_empty() {
        writeln!(out, "Assets: none cached").map_err(io_err)?;
    } else {
        writeln!(out, "Assets:").map_err(io_err)?;
        for (name, bytes) in assets {
            writeln!(out, "  {} ({})", name, human_bytes(bytes)).map_err(io_err)?;
        }
    }
    Ok(())
}

fn do_cache_clean(home: &Path, json: bool, out: &mut impl Write) -> Result<()> {
    let cache_dir = home.join("cache");
    let removed = cache_dir.exists();
    if removed {
        std::fs::remove_dir_all(&cache_dir).map_err(|e| CliError::io(&cache_dir, e))?;
    }
    if json {
        let body = json!({ "home": home.to_string_lossy(), "removed": removed });
        let s = serde_json::to_string_pretty(&body).unwrap_or_default();
        writeln!(out, "{s}").map_err(io_err)?;
    } else if removed {
        writeln!(out, "Cache cleared.").map_err(io_err)?;
    } else {
        writeln!(out, "Cache already empty.").map_err(io_err)?;
    }
    Ok(())
}

fn human_bytes(n: u64) -> String {
    if n >= 1024 * 1024 {
        format!("{} MB", n / (1024 * 1024))
    } else if n >= 1024 {
        format!("{} KB", n / 1024)
    } else {
        format!("{n} B")
    }
}

#[inline]
fn io_err(e: std::io::Error) -> CliError {
    CliError::io("<stdout>", e)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proc::testing::RecordingSpawner;
    use crate::test_support::EnvVarGuard;

    /// Every command the traced-build epilogue prints must be one the real
    /// trace parser accepts. This caught `pulp trace query --file <path>`,
    /// whose actual flag is `--trace`: a printed next step that does not parse
    /// defeats the point of the feature.
    #[test]
    fn trace_next_steps_only_suggests_commands_that_parse() {
        for argv in TRACE_NEXT_COMMANDS {
            let concrete: Vec<String> = argv
                .iter()
                .map(|tok| match *tok {
                    "\"<sql>\"" => "select 1".to_owned(),
                    "<path>" => "/tmp/pulp-epilogue-test.pftrace".to_owned(),
                    other => other.to_owned(),
                })
                .collect();
            crate::cmd::trace::parse(&concrete).unwrap_or_else(|e| {
                panic!(
                    "epilogue suggests `pulp trace {}`, which the trace parser rejects: {e}",
                    argv.join(" ")
                )
            });
        }
    }

    /// Control for the test above: prove the parser is capable of rejecting at
    /// all, so a green run there is evidence rather than a no-op.
    #[test]
    fn trace_parser_rejects_the_flag_the_epilogue_used_to_print() {
        let bad = ["query", "select 1", "--file", "/tmp/x.pftrace"].map(String::from);
        assert!(crate::cmd::trace::parse(&bad).is_err());
    }

    #[test]
    fn trace_next_steps_renders_its_suggested_commands() {
        let text = trace_next_steps("/repo/build-trace");
        for argv in TRACE_NEXT_COMMANDS {
            let rendered = format!("pulp trace {}", argv.join(" "));
            assert!(text.contains(&rendered), "missing `{rendered}` in:\n{text}");
        }
        assert!(text.contains("/repo/build-trace"), "{text}");
    }

    /// A standalone project whose `sdk_path` names an installed SDK, so a fresh
    /// configure resolves its prefix without the C++ delegate.
    fn standalone_project(root: &Path) -> ActiveProject {
        let sdk = root.join("fixture-sdk");
        std::fs::create_dir_all(sdk.join("lib/cmake/Pulp")).unwrap();
        std::fs::write(sdk.join("lib/cmake/Pulp/PulpConfig.cmake"), "").unwrap();
        std::fs::write(sdk.join("version.txt"), "0.40.0\n").unwrap();
        std::fs::write(
            root.join("pulp.toml"),
            format!("sdk_version = \"0.40.0\"\nsdk_path = '{}'\n", sdk.display()),
        )
        .unwrap();
        ActiveProject::new(root.to_path_buf(), true)
    }

    fn source_tree_fixture(root: &Path) {
        std::fs::create_dir_all(root.join("core/runtime")).unwrap();
        std::fs::write(root.join("CMakeLists.txt"), "project(Pulp)\n").unwrap();
        std::fs::write(root.join("core/runtime/foo.cpp"), "").unwrap();
        std::fs::write(root.join("core/runtime/foo.hpp"), "").unwrap();
        std::fs::write(root.join("core/runtime/bar.h"), "").unwrap();
        std::fs::create_dir_all(root.join("test")).unwrap();
        std::fs::write(root.join("test/test_foo.cpp"), "").unwrap();
        std::fs::write(root.join("test/test_bar.cpp"), "").unwrap();
        std::fs::create_dir_all(root.join("tools/deps")).unwrap();
        std::fs::write(
            root.join("tools/deps/shared-source-contract.txt"),
            "fixture-contract-v1\n",
        )
        .unwrap();
        std::fs::create_dir_all(root.join("examples/a")).unwrap();
        std::fs::create_dir_all(root.join("examples/b")).unwrap();
    }

    fn write_fake_aax_sdk(root: &Path) {
        let interfaces = root.join("Interfaces");
        std::fs::create_dir_all(&interfaces).unwrap();
        std::fs::write(interfaces.join("AAX.h"), "// fake AAX SDK marker\n").unwrap();
        std::fs::write(
            interfaces.join("AAX_Exports.cpp"),
            "// fake AAX SDK marker\n",
        )
        .unwrap();
    }

    fn configure_build(proj: &ActiveProject) {
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(proj.build_dir.join("CMakeCache.txt"), "").unwrap();
    }

    fn configure_build_for_source(build_dir: &Path, source_root: &Path) {
        std::fs::create_dir_all(build_dir).unwrap();
        std::fs::write(
            build_dir.join("CMakeCache.txt"),
            format!(
                "CMAKE_HOME_DIRECTORY:INTERNAL={}\n",
                source_root.display()
            ),
        )
        .unwrap();
    }

    fn write_setup_scripts(root: &Path) {
        std::fs::write(root.join("setup.sh"), "#!/bin/bash\n").unwrap();
        std::fs::write(root.join("setup.ps1"), "# fixture\n").unwrap();
    }

    fn make_run_binary(proj: &ActiveProject, name: &str) -> PathBuf {
        let bin = proj.build_dir.join("bin");
        std::fs::create_dir_all(&bin).unwrap();
        let target = bin.join(name);
        std::fs::write(&target, "#!/bin/sh\n").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mut perms = std::fs::metadata(&target).unwrap().permissions();
            perms.set_mode(0o755);
            std::fs::set_permissions(&target, perms).unwrap();
        }
        target
    }

    #[test]
    fn parse_build_args_captures_trace_flags() {
        let a = parse_build_args(&["--trace".to_owned(), "--allow-tracing".to_owned()]);
        assert!(a.trace && a.allow_tracing);
        // Control: neither is set by default, so the assertion above reflects
        // the flags rather than a field that is always true.
        let b = parse_build_args(&["--test".to_owned()]);
        assert!(!b.trace && !b.allow_tracing);
        // Unknown flags still fall through to passthrough, so --trace is being
        // matched rather than merely tolerated.
        assert_eq!(b.passthrough.len(), 0);
    }

    #[test]
    fn trace_flags_reject_combinations_that_would_leak_a_traced_build() {
        let bad_usage = |args: &[&str]| {
            let parsed =
                parse_build_args(&args.iter().map(|s| (*s).to_owned()).collect::<Vec<_>>());
            match check_trace_flags(&parsed) {
                Err(CliError::BadUsage(msg)) => msg,
                other => panic!("expected BadUsage for {args:?}, got {other:?}"),
            }
        };

        assert!(bad_usage(&["--allow-tracing"]).contains("--allow-tracing only applies"));
        assert!(bad_usage(&["--trace", "--install"]).contains("--allow-tracing"));
        assert!(bad_usage(&["--trace", "--format", "wam"]).contains("--format wam|wclap"));

        // Controls: every one of those is accepted once the missing piece is
        // supplied, so the rejections above are the specific combinations and
        // not a blanket refusal of --trace.
        let ok = |args: &[&str]| {
            let parsed =
                parse_build_args(&args.iter().map(|s| (*s).to_owned()).collect::<Vec<_>>());
            check_trace_flags(&parsed).is_ok()
        };
        assert!(ok(&["--trace"]));
        assert!(ok(&["--trace", "--install", "--allow-tracing"]));
        assert!(ok(&["--format", "wam"]));
        assert!(ok(&["--install"]));
    }

    #[test]
    fn parse_build_args_captures_flags() {
        let a = parse_build_args(&[
            "--watch".to_owned(),
            "--test".to_owned(),
            "--validate".to_owned(),
            "--install".to_owned(),
            "--skip-validation".to_owned(),
            "--check-identity".to_owned(),
            "--allow-identity-change".to_owned(),
            "--js-engine=v8".to_owned(),
            "--target".to_owned(),
            "pulp-gain".to_owned(),
        ]);
        assert!(a.watch && a.test && a.validate);
        assert!(a.install && a.skip_validation);
        assert!(a.check_identity && a.allow_identity_change);
        assert_eq!(a.js_engine.as_deref(), Some("v8"));
        assert_eq!(a.passthrough, vec!["--target", "pulp-gain"]);
    }

    #[test]
    fn build_delegate_argv_strips_rust_only_identity_flags() {
        let a = parse_build_args(&[
            "--install".to_owned(),
            "--check-identity".to_owned(),
            "--allow-identity-change".to_owned(),
            "--skip-validation".to_owned(),
        ]);
        assert_eq!(
            build_delegate_argv(&a),
            vec![
                "build".to_owned(),
                "--install".to_owned(),
                "--skip-validation".to_owned()
            ]
        );
    }

    #[test]
    fn build_check_identity_blocks_when_lock_missing() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        std::fs::write(
            proj.root.join("CMakeLists.txt"),
            r#"pulp_add_plugin(X PLUGIN_NAME "X" BUNDLE_ID "com.x.x" MANUFACTURER "X" VERSION "1.0.0" PLUGIN_CODE "Xxxx" MANUFACTURER_CODE "Xxxx")"#,
        )
        .unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let rc = build_with(
            &proj,
            &BuildArgs {
                check_identity: true,
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap();
        // Lock missing → exit 1, no cmake invocations made.
        assert_eq!(rc, 1);
        assert!(spawner.calls.borrow().is_empty());
        let report = String::from_utf8(out).unwrap();
        assert!(report.contains("identity"), "{report}");
    }

    #[test]
    fn build_runs_configure_then_build() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert_eq!(calls[0].program, "cmake");
        assert!(calls[0].args.iter().any(|a| a == "-B"));
        assert!(calls[1].args.iter().any(|a| a == "--build"));
    }

    // ── emitted build parallelism ───────────────────────────────────────
    //
    // A `cmake --build` with no job flag does not mean "one job" — it means
    // "ask the generator", and the generator picks: serial under Unix
    // Makefiles, cores + 2 under Ninja. Both are wrong for a shared host, and
    // neither shows up in the argv, so these assert on what is actually
    // emitted. Every case pins the environment to the Tier-0 fallback so the
    // result does not depend on whether the machine running the tests happens
    // to have a tartci lease store.

    /// Neutralize every input that could move the bound, so a test observes the
    /// Tier-0 computation and nothing else.
    fn tier0_env(mem_budget_mb: Option<&str>) -> EnvVarGuard {
        EnvVarGuard::set_many(&[
            ("PULP_TARTCI_LEASES", Some("0")),
            ("PULP_BUILD_JOBS", None),
            ("CMAKE_BUILD_PARALLEL_LEVEL", None),
            ("PULP_BUILD_MEM_BUDGET_MB", mem_budget_mb),
        ])
    }

    /// The count following `--parallel` in an emitted argv, if any.
    fn emitted_parallel(inv: &Invocation) -> Option<u32> {
        let idx = inv.args.iter().position(|a| a == "--parallel")?;
        inv.args.get(idx + 1).and_then(|v| v.parse().ok())
    }

    #[test]
    fn build_emits_a_bounded_job_count() {
        let _env = tier0_env(None);
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        let calls = spawner.calls.borrow();
        let build = &calls[0];
        assert!(build.args.iter().any(|a| a == "--build"));
        let jobs = emitted_parallel(build)
            .unwrap_or_else(|| panic!("build command carries no job bound: {:?}", build.args));
        let cores = std::thread::available_parallelism().map_or(1, std::num::NonZeroUsize::get);
        assert!(jobs >= 1, "bound must allow progress: {jobs}");
        assert!(
            jobs as usize <= cores,
            "emitted bound {jobs} claims more than this host's {cores} cores"
        );
        // Nested cmake invocations inherit the same bound.
        assert_eq!(
            build
                .envs
                .iter()
                .find(|(k, _)| k == "CMAKE_BUILD_PARALLEL_LEVEL")
                .map(|(_, v)| v.as_str()),
            Some(jobs.to_string().as_str())
        );
    }

    #[test]
    fn build_leaves_a_caller_supplied_job_count_alone() {
        let _env = tier0_env(None);
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs {
            passthrough: vec!["-j8".to_owned()],
            ..Default::default()
        };
        build_with(&proj, &args, &spawner, &mut out).unwrap();

        let calls = spawner.calls.borrow();
        let build = &calls[0];
        assert!(build.args.iter().any(|a| a == "-j8"), "{:?}", build.args);
        assert!(
            !build.args.iter().any(|a| a == "--parallel" || a == "-j"),
            "a second, conflicting job flag was added: {:?}",
            build.args
        );
        assert!(
            !build
                .envs
                .iter()
                .any(|(k, _)| k == "CMAKE_BUILD_PARALLEL_LEVEL"),
            "the caller's -j8 was undercut by an exported level: {:?}",
            build.envs
        );
    }

    #[test]
    fn build_memory_budget_lowers_the_emitted_bound() {
        let _env = tier0_env(Some("1536"));
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        // One compile job's worth of RAM admits exactly one job, on any host.
        let calls = spawner.calls.borrow();
        assert_eq!(emitted_parallel(&calls[0]), Some(1), "{:?}", calls[0].args);
    }

    #[test]
    fn build_puts_the_bound_ahead_of_the_native_tool_separator() {
        let _env = tier0_env(None);
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs {
            passthrough: vec!["--".to_owned(), "-v".to_owned()],
            ..Default::default()
        };
        build_with(&proj, &args, &spawner, &mut out).unwrap();

        // Everything after `--` is handed to make/ninja; a `--parallel` there
        // is not a bound, it is an argument the native tool rejects.
        let calls = spawner.calls.borrow();
        let build = &calls[0];
        let flag = build
            .args
            .iter()
            .position(|a| a == "--parallel")
            .unwrap_or_else(|| panic!("build carries no job bound: {:?}", build.args));
        let sep = build
            .args
            .iter()
            .position(|a| a == "--")
            .expect("separator kept");
        assert!(
            flag < sep,
            "bound landed past the separator: {:?}",
            build.args
        );
    }

    #[test]
    fn web_build_emits_a_bounded_job_count() {
        let _env = tier0_env(None);
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        let args = BuildArgs {
            web_format: Some("wam".to_owned()),
            ..Default::default()
        };
        build_with(&proj, &args, &spawner, &mut out).unwrap();

        let calls = spawner.calls.borrow();
        let build = &calls[1];
        assert!(build.args.iter().any(|a| a == "--build"));
        assert!(
            emitted_parallel(build).is_some_and(|jobs| jobs >= 1),
            "web build command carries no job bound: {:?}",
            build.args
        );
    }

    #[test]
    fn build_preserves_governed_child_failure_status() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::with_codes(vec![23]);
        let mut out = Vec::new();
        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        assert_eq!(rc, 23);
        assert_eq!(spawner.calls.borrow().len(), 1);
    }

    #[test]
    fn source_tree_build_prepares_dependencies_before_required_configure() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        write_setup_scripts(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        let spawner = RecordingSpawner::with_codes(vec![0, 0, 0]);
        let mut out = Vec::new();

        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 3);
        assert_eq!(
            calls[0].program,
            if cfg!(windows) { "powershell" } else { "bash" }
        );
        assert!(calls[0].args.iter().any(|a| a == "--deps-only"));
        assert!(calls[0].args.iter().any(|a| a == "--non-interactive"));
        assert_eq!(calls[0].cwd.as_deref(), Some(proj.root.as_path()));
        assert_eq!(calls[1].program, "cmake");
        assert!(calls[1]
            .args
            .iter()
            .any(|a| a == "-DPULP_REQUIRE_CHECKOUT_DEPENDENCIES=ON"));
        assert!(calls[2].args.iter().any(|a| a == "--build"));
    }

    #[test]
    fn source_tree_build_stops_when_dependency_bootstrap_fails() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        write_setup_scripts(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        let spawner = RecordingSpawner::with_codes(vec![23]);
        let mut out = Vec::new();

        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        assert_eq!(rc, 23);
        assert_eq!(spawner.calls.borrow().len(), 1);
    }

    #[test]
    fn source_tree_build_can_skip_bootstrap_but_keeps_fail_closed_configure() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();

        let rc =
            build_with_dependency_policy(&proj, &BuildArgs::default(), &spawner, &mut out, true)
                .unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert_eq!(calls[0].program, "cmake");
        assert!(calls[0]
            .args
            .iter()
            .any(|a| a == "-DPULP_REQUIRE_CHECKOUT_DEPENDENCIES=ON"));
        assert!(String::from_utf8(out)
            .unwrap()
            .contains("PULP_SKIP_DEPENDENCY_BOOTSTRAP"));
    }

    #[test]
    fn source_tree_build_repairs_a_configure_that_omitted_dependencies() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        write_setup_scripts(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        configure_build(&proj); // Empty cache represents the old false-green.
        let spawner = RecordingSpawner::with_codes(vec![0, 0, 0]);
        let mut out = Vec::new();

        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 3);
        assert!(calls[0].args.iter().any(|a| a == "--deps-only"));
        assert!(calls[1]
            .args
            .iter()
            .any(|a| a == "-DPULP_REQUIRE_CHECKOUT_DEPENDENCIES=ON"));
    }

    #[test]
    fn parse_build_args_captures_web_format() {
        assert_eq!(parse_build_args(&[]).web_format, None);
        assert_eq!(
            parse_build_args(&["--format".to_owned(), "wam".to_owned()]).web_format.as_deref(),
            Some("wam")
        );
        assert_eq!(
            parse_build_args(&["-f".to_owned(), "wclap".to_owned()]).web_format.as_deref(),
            Some("wclap")
        );
        assert_eq!(
            parse_build_args(&["--format=wam".to_owned()]).web_format.as_deref(),
            Some("wam")
        );
        // The format value must not leak into cmake passthrough.
        let a = parse_build_args(&["--format".to_owned(), "wclap".to_owned(), "-j8".to_owned()]);
        assert_eq!(a.web_format.as_deref(), Some("wclap"));
        assert_eq!(a.passthrough, vec!["-j8"]);
    }

    #[test]
    fn build_wam_configures_with_emcmake_into_build_wam() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        let args = BuildArgs { web_format: Some("wam".to_owned()), ..Default::default() };
        let rc = build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert_eq!(calls[0].program, "emcmake");
        assert_eq!(calls[0].args[0], "cmake");
        assert!(calls[0].args.iter().any(|a| a.ends_with("build-wam")));
        assert_eq!(calls[1].program, "cmake");
        assert!(calls[1].args.iter().any(|a| a == "--build"));
        assert!(calls[1].args.iter().any(|a| a.ends_with("build-wam")));
    }

    #[test]
    fn build_wam_preserves_build_failure_status_and_parallel_env() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::with_codes(vec![0, 17]);
        let mut out = Vec::new();
        let args = BuildArgs { web_format: Some("wam".to_owned()), ..Default::default() };
        let rc = build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(rc, 17);
        let calls = spawner.calls.borrow();
        assert!(calls[1].envs.iter().any(|(key, value)| {
            key == "CMAKE_BUILD_PARALLEL_LEVEL" && value.parse::<u32>().unwrap() > 0
        }));
    }

    #[test]
    fn build_wclap_configures_with_wasi_toolchain_into_build_wclap() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        // wclap requires the wasi-sdk toolchain file in the checkout.
        std::fs::create_dir_all(proj.root.join("tools/cmake")).unwrap();
        std::fs::write(proj.root.join("tools/cmake/wasi-toolchain.cmake"), "").unwrap();
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        let args = BuildArgs { web_format: Some("wclap".to_owned()), ..Default::default() };
        let rc = build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert_eq!(calls[0].program, "cmake");
        assert!(calls[0]
            .args
            .iter()
            .any(|a| a.starts_with("-DCMAKE_TOOLCHAIN_FILE=") && a.contains("wasi-toolchain.cmake")));
        assert!(calls[0].args.iter().any(|a| a.ends_with("build-wclap")));
        assert!(calls[1].args.iter().any(|a| a == "--build"));
    }

    #[test]
    fn build_wclap_without_toolchain_errors() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs { web_format: Some("wclap".to_owned()), ..Default::default() };
        let err = build_with(&proj, &args, &spawner, &mut out).unwrap_err();
        assert!(matches!(err, CliError::Other(_)));
        assert!(spawner.calls.borrow().is_empty());
    }

    #[test]
    fn build_unknown_web_format_errors() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs { web_format: Some("vst3".to_owned()), ..Default::default() };
        let err = build_with(&proj, &args, &spawner, &mut out).unwrap_err();
        assert!(matches!(err, CliError::BadUsage(_)));
        assert!(spawner.calls.borrow().is_empty());
    }

    #[test]
    fn build_web_format_rejects_install() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs {
            web_format: Some("wam".to_owned()),
            install: true,
            ..Default::default()
        };
        let err = build_with(&proj, &args, &spawner, &mut out).unwrap_err();
        assert!(matches!(err, CliError::BadUsage(_)));
        assert!(spawner.calls.borrow().is_empty());
    }

    // ── configure defaults: generator, build type, examples ─────────────

    fn defaults(inputs: ConfigureDefaults<'_>) -> Vec<String> {
        configure_default_args(&inputs)
    }

    #[test]
    fn fresh_source_configure_pins_ninja_release_and_examples_off() {
        let args = defaults(ConfigureDefaults {
            ninja_available: true,
            source_checkout: true,
            ..Default::default()
        });
        assert_eq!(
            args,
            [
                "-G",
                "Ninja",
                "-DCMAKE_BUILD_TYPE=Release",
                "-DPULP_BUILD_EXAMPLES=OFF",
                "-DPULP_DEV_BUILD=ON"
            ]
        );
    }

    #[test]
    fn developer_loop_compiles_the_dev_build_in_and_keeps_a_recorded_value() {
        let fresh = defaults(ConfigureDefaults::default());
        assert!(fresh.iter().any(|a| a == "-DPULP_DEV_BUILD=ON"), "{fresh:?}");
        let unrecorded = defaults(ConfigureDefaults {
            existing_cache: Some("CMAKE_BUILD_TYPE:STRING=Release\n"),
            ..Default::default()
        });
        assert_eq!(unrecorded, ["-DPULP_DEV_BUILD=ON"]);
        let off = defaults(ConfigureDefaults {
            existing_cache: Some("CMAKE_BUILD_TYPE:STRING=Release\nPULP_DEV_BUILD:BOOL=OFF\n"),
            ..Default::default()
        });
        assert!(off.is_empty(), "a deliberate OFF must be kept: {off:?}");
    }

    #[test]
    fn fresh_configure_without_ninja_leaves_generator_to_cmake() {
        let args = defaults(ConfigureDefaults {
            ninja_available: false,
            source_checkout: true,
            ..Default::default()
        });
        assert!(!args.iter().any(|a| a == "-G"), "{args:?}");
        assert!(args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Release"));
    }

    #[test]
    fn build_type_env_overrides_the_release_default() {
        let args = defaults(ConfigureDefaults {
            ninja_available: true,
            build_type_env: Some("Debug"),
            ..Default::default()
        });
        assert!(args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Debug"), "{args:?}");
        assert!(!args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Release"));
        // An empty value is "unset", not an empty build type.
        let args = defaults(ConfigureDefaults {
            build_type_env: Some(""),
            ..Default::default()
        });
        assert!(args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Release"), "{args:?}");
    }

    #[test]
    fn existing_cache_keeps_its_generator_build_type_and_examples() {
        let cache = "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n\
                     CMAKE_BUILD_TYPE:STRING=Debug\n\
                     PULP_BUILD_EXAMPLES:BOOL=ON\n\
                     PULP_DEV_BUILD:BOOL=ON\n";
        let args = defaults(ConfigureDefaults {
            existing_cache: Some(cache),
            ninja_available: true,
            source_checkout: true,
            ..Default::default()
        });
        assert!(args.is_empty(), "an existing dir must not be flipped: {args:?}");
    }

    #[test]
    fn existing_cache_with_empty_build_type_gets_release() {
        let cache = "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\nCMAKE_BUILD_TYPE:STRING=\n\
                     PULP_DEV_BUILD:BOOL=ON\n";
        let args = defaults(ConfigureDefaults {
            existing_cache: Some(cache),
            ninja_available: true,
            source_checkout: true,
            ..Default::default()
        });
        assert_eq!(args, ["-DCMAKE_BUILD_TYPE=Release"]);
    }

    #[test]
    fn examples_flag_opts_in_and_standalone_projects_never_get_the_option() {
        let on = defaults(ConfigureDefaults {
            existing_cache: Some(
                "PULP_BUILD_EXAMPLES:BOOL=OFF\nCMAKE_BUILD_TYPE:STRING=Release\nPULP_DEV_BUILD:BOOL=ON\n",
            ),
            examples: true,
            source_checkout: true,
            ..Default::default()
        });
        assert_eq!(on, ["-DPULP_BUILD_EXAMPLES=ON"]);
        let standalone = defaults(ConfigureDefaults {
            ninja_available: true,
            examples: true,
            source_checkout: false,
            ..Default::default()
        });
        assert!(
            !standalone.iter().any(|a| a.starts_with("-DPULP_BUILD_EXAMPLES")),
            "{standalone:?}"
        );
    }

    // ── migrating a slow existing build dir ─────────────────────────────

    const MAKEFILES_DEBUG_EXAMPLES: &str = "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n\
                                            CMAKE_BUILD_TYPE:STRING=Debug\n\
                                            PULP_BUILD_EXAMPLES:BOOL=ON\n";

    fn reasons(cache: &str, ninja: bool, env: Option<&str>, examples: bool) -> Vec<String> {
        stale_build_config_reasons(&ConfigureDefaults {
            existing_cache: Some(cache),
            ninja_available: ninja,
            build_type_env: env,
            examples,
            source_checkout: true,
        })
    }

    #[test]
    fn stale_reasons_name_makefiles_debug_and_examples() {
        assert_eq!(
            reasons(MAKEFILES_DEBUG_EXAMPLES, true, None, false),
            ["Unix Makefiles", "Debug", "examples ON"]
        );
        // Without ninja the generator stays; the build type still migrates.
        assert_eq!(
            reasons(MAKEFILES_DEBUG_EXAMPLES, false, None, true),
            ["Debug"]
        );
        let empty_type = "CMAKE_GENERATOR:INTERNAL=Unix Makefiles\nCMAKE_BUILD_TYPE:STRING=\n";
        assert_eq!(reasons(empty_type, false, None, false), ["no build type"]);
    }

    #[test]
    fn stale_reasons_respect_explicit_requests_and_good_dirs() {
        // PULP_BUILD_TYPE=Debug plus --examples asks for exactly this dir.
        assert_eq!(
            reasons(MAKEFILES_DEBUG_EXAMPLES, false, Some("debug"), true),
            Vec::<String>::new()
        );
        let good = "CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_BUILD_TYPE:STRING=Release\n\
                    PULP_BUILD_EXAMPLES:BOOL=OFF\n";
        assert!(reasons(good, true, None, false).is_empty());
        // IDE generators are a deliberate choice and carry no build type.
        assert!(reasons("CMAKE_GENERATOR:INTERNAL=Xcode\n", true, None, false).is_empty());
        // A cache with no generator is not a real configure.
        assert!(reasons("CMAKE_BUILD_TYPE:STRING=Debug\n", true, None, false).is_empty());
        // Standalone projects have no examples option to migrate.
        let standalone = stale_build_config_reasons(&ConfigureDefaults {
            existing_cache: Some("CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_BUILD_TYPE:STRING=Release\n\
                                  PULP_BUILD_EXAMPLES:BOOL=ON\n"),
            ninja_available: true,
            source_checkout: false,
            ..Default::default()
        });
        assert!(standalone.is_empty(), "{standalone:?}");
    }

    fn complete_checkout_with_cache(root: &Path, cache: &str) -> ActiveProject {
        source_tree_fixture(root);
        std::fs::create_dir_all(root.join("external/vst3sdk/pluginterfaces")).unwrap();
        let proj = ActiveProject::new(root.to_path_buf(), false);
        std::fs::create_dir_all(proj.build_dir.join("CMakeFiles/obj")).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            format!(
                "{cache}PULP_REQUIRE_CHECKOUT_DEPENDENCIES:BOOL=ON\n\
                 PULP_HAS_VST3:INTERNAL=ON\n\
                 PULP_CHECKOUT_REQUIRES_AUSDK:INTERNAL=OFF\n\
                 PULP_CHECKOUT_DEPENDENCY_CONTRACT:INTERNAL=fixture-contract-v1\n"
            ),
        )
        .unwrap();
        assert!(proj.checkout_dependencies_enabled(), "fixture cache must be complete");
        proj
    }

    #[test]
    fn build_migrates_a_debug_examples_on_build_dir() {
        let _env = EnvVarGuard::set_many(&[
            ("PULP_BUILD_TYPE", None),
            (KEEP_BUILD_CONFIG_ENV, None),
        ]);
        let td = tempfile::tempdir().unwrap();
        let proj = complete_checkout_with_cache(td.path(), MAKEFILES_DEBUG_EXAMPLES);
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        build_with_dependency_policy(&proj, &BuildArgs::default(), &spawner, &mut out, true)
            .unwrap();
        let calls = spawner.calls.borrow();
        let cfg = &calls[0];
        assert!(cfg.args.iter().any(|a| a == "-B"), "configure expected: {:?}", cfg.args);
        assert!(cfg.args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Release"), "{:?}", cfg.args);
        assert!(cfg.args.iter().any(|a| a == "-DPULP_BUILD_EXAMPLES=OFF"), "{:?}", cfg.args);
        let aside = proj.build_dir.join(PRE_MIGRATION_DIR);
        assert!(aside.join("CMakeCache.txt").is_file());
        assert!(aside.join("CMakeFiles/obj").is_dir());
        assert!(!proj.build_dir.join("CMakeCache.txt").exists());
        let report = String::from_utf8(out).unwrap();
        let lines: Vec<_> = report.lines().filter(|l| l.starts_with("Reconfiguring")).collect();
        assert_eq!(lines.len(), 1, "{report}");
        assert!(lines[0].contains("Debug") && lines[0].contains("examples ON"), "{report}");
    }

    #[test]
    fn build_keeps_a_matching_or_opted_out_build_dir() {
        let good = "CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_BUILD_TYPE:STRING=Release\n\
                    PULP_BUILD_EXAMPLES:BOOL=OFF\n";
        for (cache, keep) in [(good, None), (MAKEFILES_DEBUG_EXAMPLES, Some("1"))] {
            let _env = EnvVarGuard::set_many(&[
                ("PULP_BUILD_TYPE", None),
                (KEEP_BUILD_CONFIG_ENV, keep),
            ]);
            let td = tempfile::tempdir().unwrap();
            let proj = complete_checkout_with_cache(td.path(), cache);
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            build_with_dependency_policy(&proj, &BuildArgs::default(), &spawner, &mut out, true)
                .unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 1, "no configure expected for {cache:?}");
            assert!(calls[0].args.iter().any(|a| a == "--build"));
            assert!(proj.build_dir.join("CMakeCache.txt").is_file());
            assert!(!proj.build_dir.join(PRE_MIGRATION_DIR).exists());
        }
    }

    #[test]
    fn cmake_cache_value_reads_typed_entries() {
        let cache = "// comment\nCMAKE_BUILD_TYPE:STRING=Release\nFOO:BOOL=ON\n";
        assert_eq!(cmake_cache_value(cache, "CMAKE_BUILD_TYPE"), Some("Release"));
        assert_eq!(cmake_cache_value(cache, "FOO"), Some("ON"));
        assert_eq!(cmake_cache_value(cache, "MISSING"), None);
    }

    #[test]
    fn parse_build_args_captures_examples() {
        let a = parse_build_args(&["--examples".to_owned()]);
        assert!(a.examples);
        assert!(a.passthrough.is_empty(), "--examples must not reach cmake --build");
    }

    #[test]
    fn fresh_source_build_configures_with_release_and_examples_off() {
        let _env = EnvVarGuard::set_many(&[("PULP_BUILD_TYPE", None)]);
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        build_with_dependency_policy(&proj, &BuildArgs::default(), &spawner, &mut out, true)
            .unwrap();
        let calls = spawner.calls.borrow();
        let cfg = &calls[0];
        assert_eq!(cfg.program, "cmake");
        assert!(cfg.args.iter().any(|a| a == "-DCMAKE_BUILD_TYPE=Release"), "{:?}", cfg.args);
        assert!(cfg.args.iter().any(|a| a == "-DPULP_BUILD_EXAMPLES=OFF"), "{:?}", cfg.args);
    }

    #[test]
    fn examples_flag_reconfigures_a_cache_that_has_examples_off() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            "PULP_BUILD_EXAMPLES:BOOL=OFF\nCMAKE_BUILD_TYPE:STRING=Release\n",
        )
        .unwrap();
        // A standalone project ignores --examples: no reconfigure.
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs { examples: true, ..Default::default() };
        build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(spawner.calls.borrow().len(), 1);

        // A source checkout whose cache is otherwise complete: only the
        // examples request can trigger a reconfigure.
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        std::fs::create_dir_all(td.path().join("external/vst3sdk/pluginterfaces")).unwrap();
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            "PULP_BUILD_EXAMPLES:BOOL=OFF\n\
             CMAKE_BUILD_TYPE:STRING=Release\n\
             PULP_REQUIRE_CHECKOUT_DEPENDENCIES:BOOL=ON\n\
             PULP_HAS_VST3:INTERNAL=ON\n\
             PULP_CHECKOUT_REQUIRES_AUSDK:INTERNAL=OFF\n\
             PULP_CHECKOUT_DEPENDENCY_CONTRACT:INTERNAL=fixture-contract-v1\n",
        )
        .unwrap();
        assert!(proj.checkout_dependencies_enabled(), "fixture cache must be complete");
        // Control: without --examples the complete cache builds directly.
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with_dependency_policy(&proj, &BuildArgs::default(), &spawner, &mut out, true)
            .unwrap();
        assert_eq!(spawner.calls.borrow().len(), 1);
        assert!(spawner.calls.borrow()[0].args.iter().any(|a| a == "--build"));

        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        build_with_dependency_policy(&proj, &args, &spawner, &mut out, true).unwrap();
        let calls = spawner.calls.borrow();
        let cfg = &calls[0];
        assert_eq!(cfg.program, "cmake");
        assert!(cfg.args.iter().any(|a| a == "-DPULP_BUILD_EXAMPLES=ON"), "{:?}", cfg.args);
        assert!(!cfg.args.iter().any(|a| a == "-G"), "{:?}", cfg.args);
    }

    #[test]
    fn parse_build_args_captures_dev_shared() {
        let a = parse_build_args(&["--dev-shared".to_owned()]);
        assert!(a.dev_shared);
        assert!(a.passthrough.is_empty(), "--dev-shared must not reach cmake --build");
        assert!(build_delegate_argv(&a).iter().any(|x| x == "--dev-shared"));
    }

    #[test]
    fn dev_shared_wanted_and_change_follow_the_cache() {
        assert!(dev_shared_ui_wanted(true, None));
        assert!(!dev_shared_ui_wanted(true, Some("0")));
        assert!(dev_shared_ui_wanted(false, Some("ON")));
        assert!(dev_shared_ui_wanted(true, Some(" ")), "an empty value is unset");
        let on = "PULP_DEV_SHARED_UI:BOOL=ON\n";
        let off = "PULP_DEV_SHARED_UI:BOOL=OFF\n";
        assert_eq!(dev_shared_ui_change(None, false), None);
        assert_eq!(dev_shared_ui_change(Some(off), false), None);
        assert_eq!(dev_shared_ui_change(Some(""), false), None);
        assert_eq!(dev_shared_ui_change(Some(on), false), Some(false));
        assert_eq!(dev_shared_ui_change(None, true), Some(true));
        assert_eq!(dev_shared_ui_change(Some(off), true), Some(true));
        assert_eq!(dev_shared_ui_change(Some(on), true), None);
    }

    #[test]
    fn build_switches_a_dev_shared_cache_back_to_static_links() {
        let _env = EnvVarGuard::set_many(&[("PULP_DEV_SHARED_UI", None)]);
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        let cache = proj.build_dir.join("CMakeCache.txt");
        // Control: a static cache builds without configuring.
        std::fs::write(&cache, "CMAKE_PREFIX_PATH:PATH=/sdk\nPULP_DEV_SHARED_UI:BOOL=OFF\n")
            .unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        assert_eq!(spawner.calls.borrow().len(), 1);

        std::fs::write(&cache, "CMAKE_PREFIX_PATH:PATH=/sdk\nPULP_DEV_SHARED_UI:BOOL=ON\n")
            .unwrap();
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        assert!(calls[0].args.iter().any(|a| a == "-DPULP_DEV_SHARED_UI=OFF"), "{:?}", calls[0].args);
        assert!(String::from_utf8_lossy(&out).contains("back to static plug-in links"));

        // `--dev-shared` keeps it on: no reconfigure.
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = BuildArgs { dev_shared: true, ..Default::default() };
        build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(spawner.calls.borrow().len(), 1);
    }

    #[test]
    fn build_skips_configure_when_cache_present() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 1);
        assert!(calls[0].args.iter().any(|a| a == "--build"));
    }

    #[test]
    fn build_rejects_cache_from_another_checkout_before_spawning_cmake() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let old_checkout = td.path().join("old-checkout");
        configure_build_for_source(&proj.build_dir, &old_checkout);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();

        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();

        assert_eq!(rc, 1);
        assert!(spawner.calls.borrow().is_empty());
        let report = String::from_utf8(out).unwrap();
        assert!(report.contains("stale CMake build context"), "{report}");
        assert!(report.contains(&old_checkout.display().to_string()), "{report}");
        assert!(report.contains(&proj.root.display().to_string()), "{report}");
        assert!(report.contains("Reconfigure"), "{report}");
    }

    #[test]
    fn trace_build_rejects_cache_from_another_checkout() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        let old_checkout = td.path().join("old-trace-checkout");
        configure_build_for_source(&proj.trace_build_dir(), &old_checkout);
        std::fs::OpenOptions::new()
            .append(true)
            .open(proj.trace_build_dir().join("CMakeCache.txt"))
            .unwrap()
            .write_all(b"PULP_TRACING:BOOL=ON\n")
            .unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();

        let rc = build_with(
            &proj,
            &BuildArgs {
                trace: true,
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap();

        assert_eq!(rc, 1);
        assert!(spawner.calls.borrow().is_empty());
        assert!(String::from_utf8(out)
            .unwrap()
            .contains("stale CMake build context"));
    }

    #[test]
    fn web_build_rejects_cache_from_another_checkout_before_spawning_cmake() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let old_checkout = td.path().join("old-web-checkout");
        let web_build = proj.root.join("build-wam");
        configure_build_for_source(&web_build, &old_checkout);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();

        let rc = build_with(
            &proj,
            &BuildArgs {
                web_format: Some("wam".to_owned()),
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap();

        assert_eq!(rc, 1);
        assert!(spawner.calls.borrow().is_empty());
        assert!(String::from_utf8(out)
            .unwrap()
            .contains("stale CMake build context"));
    }

    #[test]
    fn build_watch_errors() {
        let _guard = EnvVarGuard::set(crate::fallthrough::DISABLE_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let err = build_with(
            &proj,
            &BuildArgs {
                watch: true,
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap_err();
        assert!(matches!(err, CliError::BadUsage(_)));
    }

    #[test]
    fn build_skip_validation_without_install_errors_before_cmake() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let err = build_with(
            &proj,
            &BuildArgs {
                skip_validation: true,
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap_err();
        assert!(matches!(err, CliError::BadUsage(msg) if msg.contains("--skip-validation")));
        assert!(spawner.calls.borrow().is_empty());
    }

    #[test]
    fn build_with_test_runs_ctest_after_build() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::with_codes(vec![0, 0]);
        let mut out = Vec::new();
        build_with(
            &proj,
            &BuildArgs {
                test: true,
                ..Default::default()
            },
            &spawner,
            &mut out,
        )
        .unwrap();
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert_eq!(calls[1].program, "ctest");
    }

    #[test]
    fn test_builds_first_when_unconfigured() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let spawner = RecordingSpawner::with_codes(vec![0, 0, 0]);
        let mut out = Vec::new();
        test_with(&proj, &[], &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        // configure + build + ctest
        assert_eq!(calls.len(), 3);
        assert_eq!(calls[2].program, "ctest");
    }

    #[test]
    fn test_rejects_cache_from_another_checkout_before_ctest() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let old_checkout = td.path().join("old-test-checkout");
        configure_build_for_source(&proj.build_dir, &old_checkout);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();

        let rc = test_with(&proj, &[], &spawner, &mut out).unwrap();

        assert_eq!(rc, 1);
        assert!(spawner.calls.borrow().is_empty());
        assert!(String::from_utf8(out)
            .unwrap()
            .contains("stale CMake build context"));
    }

    #[test]
    fn test_repairs_a_stale_source_dependency_contract_before_ctest() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        write_setup_scripts(td.path());
        let proj = ActiveProject::new(td.path().to_path_buf(), false);
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            "PULP_CHECKOUT_DEPENDENCY_CONTRACT:INTERNAL=fixture-contract-v0\n\
             PULP_REQUIRE_CHECKOUT_DEPENDENCIES:BOOL=ON\n\
             PULP_HAS_VST3:INTERNAL=TRUE\n\
             PULP_CHECKOUT_REQUIRES_AUSDK:INTERNAL=FALSE\n",
        )
        .unwrap();
        let spawner = RecordingSpawner::with_codes(vec![0, 0, 0, 0]);
        let mut out = Vec::new();

        test_with(&proj, &[], &spawner, &mut out).unwrap();

        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 4); // setup + configure + build + ctest
        assert!(calls[0].args.iter().any(|a| a == "--deps-only"));
        assert_eq!(calls[3].program, "ctest");
    }

    #[test]
    fn test_forwards_extra_args() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        test_with(
            &proj,
            &["-R".to_owned(), "Knob".to_owned()],
            &spawner,
            &mut out,
        )
        .unwrap();
        let calls = spawner.calls.borrow();
        assert!(calls[0].args.iter().any(|a| a == "-R"));
        assert!(calls[0].args.iter().any(|a| a == "Knob"));
    }

    #[test]
    fn parse_run_args_extracts_target_and_passthrough() {
        let a = parse_run_args(&[
            "pulp-gain-standalone".to_owned(),
            "--".to_owned(),
            "--input".to_owned(),
            "sample.wav".to_owned(),
        ]);
        assert_eq!(a.target_name, "pulp-gain-standalone");
        assert_eq!(a.user_pass_through, vec!["--input", "sample.wav"]);
    }

    #[test]
    fn find_run_binary_locates_by_name_under_bin() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let bin = proj.build_dir.join("bin");
        std::fs::create_dir_all(&bin).unwrap();
        let target = bin.join("my-app");
        std::fs::write(&target, "#!/bin/sh\n").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mut perms = std::fs::metadata(&target).unwrap().permissions();
            perms.set_mode(0o755);
            std::fs::set_permissions(&target, perms).unwrap();
        }
        let found = find_run_binary(&proj, Some("my-app")).expect("found");
        assert_eq!(found, target);
    }

    #[test]
    fn find_app_bundle_picks_first_executable_in_macos_dir() {
        let td = tempfile::tempdir().unwrap();
        let bundle = td.path().join("My.app/Contents/MacOS");
        std::fs::create_dir_all(&bundle).unwrap();
        let app = bundle.join("My");
        std::fs::write(&app, "#!/bin/sh\n").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mut perms = std::fs::metadata(&app).unwrap().permissions();
            perms.set_mode(0o755);
            std::fs::set_permissions(&app, perms).unwrap();
        }
        let found = find_app_bundle(td.path()).expect("found");
        assert_eq!(found, app);
    }

    #[test]
    fn find_app_bundle_ignores_non_app_directories() {
        let td = tempfile::tempdir().unwrap();
        std::fs::create_dir_all(td.path().join("NotAnApp/Contents/MacOS")).unwrap();
        assert!(find_app_bundle(td.path()).is_none());
    }

    #[test]
    fn find_run_binary_skips_test_binaries_when_target_absent() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        let bin = proj.build_dir.join("bin");
        std::fs::create_dir_all(&bin).unwrap();
        for name in ["my-test", "real-app"] {
            let p = bin.join(name);
            std::fs::write(&p, "").unwrap();
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let mut perms = std::fs::metadata(&p).unwrap().permissions();
                perms.set_mode(0o755);
                std::fs::set_permissions(&p, perms).unwrap();
            }
        }
        let found = find_run_binary(&proj, None).expect("found");
        assert!(found.to_string_lossy().ends_with("real-app"));
    }

    #[test]
    fn clean_reports_nothing_when_absent() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("pulp.toml"), "").unwrap();
        let mut out = Vec::new();
        clean(td.path(), &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("Nothing to clean"));
    }

    #[test]
    fn clean_removes_build_dir() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("pulp.toml"), "").unwrap();
        std::fs::create_dir_all(td.path().join("build").join("sub")).unwrap();
        let mut out = Vec::new();
        clean(td.path(), &mut out).unwrap();
        assert!(!td.path().join("build").exists());
    }

    struct StubGitProbe {
        branch: Option<String>,
        commit: Option<String>,
    }

    impl GitProbe for StubGitProbe {
        fn probe(&self, _cwd: &Path) -> (Option<String>, Option<String>) {
            (self.branch.clone(), self.commit.clone())
        }
    }

    #[test]
    fn status_reports_standalone_mode_with_git_probe() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("pulp.toml"), "sdk_version = \"9.9.9\"\n").unwrap();
        let probe = StubGitProbe {
            branch: Some("feature/demo".to_owned()),
            commit: Some("abc1234 hello world".to_owned()),
        };
        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("Mode: sdk mode"));
        assert!(s.contains("Branch: feature/demo"));
        assert!(s.contains("Commit: abc1234 hello world"));
        assert!(s.contains("SDK version: 9.9.9"));
        assert!(s.contains("Build: not configured"));
    }

    #[test]
    fn status_source_tree_reports_counts_and_formats() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };
        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("Mode: source-tree mode"));
        assert!(s.contains("Source files: 1 impl, 2 headers"));
        assert!(s.contains("Test files: 2"));
        assert!(s.contains("Examples: 2"));
        assert!(s.contains("Plugin Formats:"));
        assert!(s.contains("VST3: SDK not found"));
        assert!(s.contains("CLAP: available"));
    }

    #[test]
    fn status_warns_when_perfetto_tracing_compiled_in() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let proj = project::resolve(td.path()).unwrap();
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            "PULP_TRACING:BOOL=ON\n",
        )
        .unwrap();
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };
        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(
            s.contains("Perfetto tracing is COMPILED IN"),
            "expected tracing warning, got: {s}"
        );
        assert!(s.contains("-DPULP_TRACING=OFF"), "{s}");
    }

    #[test]
    fn status_omits_tracing_warning_when_off() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let proj = project::resolve(td.path()).unwrap();
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            "PULP_TRACING:BOOL=OFF\n",
        )
        .unwrap();
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };
        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(!s.contains("Perfetto tracing is COMPILED IN"), "{s}");
    }

    #[test]
    fn status_aax_ignores_existing_non_sdk_env_path() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let home = tempfile::tempdir().unwrap();
        let non_sdk = tempfile::tempdir().unwrap();
        let _env = EnvVarGuard::set_many(&[
            ("PULP_AAX_SDK_DIR", Some(non_sdk.path().to_str().unwrap())),
            ("HOME", Some(home.path().to_str().unwrap())),
            ("USERPROFILE", Some(home.path().to_str().unwrap())),
        ]);
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        if aax_sdk::supported_on_host() {
            assert!(s.contains("AAX:  optional (set PULP_AAX_SDK_DIR"), "{s}");
            assert!(!s.contains("AAX:  optional SDK found"), "{s}");
        } else {
            assert!(s.contains("AAX:  unsupported on Linux/Ubuntu"), "{s}");
        }
    }

    #[test]
    fn status_aax_auto_discovers_standard_user_sdk() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let home = tempfile::tempdir().unwrap();
        let sdk = home.path().join("SDKs/avid/aax-sdk/current");
        write_fake_aax_sdk(&sdk);
        let _env = EnvVarGuard::set_many(&[
            ("PULP_AAX_SDK_DIR", None),
            ("HOME", Some(home.path().to_str().unwrap())),
            ("USERPROFILE", Some(home.path().to_str().unwrap())),
        ]);
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        if aax_sdk::supported_on_host() {
            assert!(
                s.contains(&format!("AAX:  optional SDK found at {}", sdk.display())),
                "{s}"
            );
        } else {
            assert!(s.contains("AAX:  unsupported on Linux/Ubuntu"), "{s}");
        }
    }

    #[test]
    fn status_source_tree_reports_manual_pr_workflow_from_config() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let home = tempfile::tempdir().unwrap();
        std::fs::write(
            home.path().join("config.toml"),
            "[pr]\nworkflow = \"manual\"\n",
        )
        .unwrap();
        let _env = EnvVarGuard::set_many(&[
            ("PULP_HOME", Some(home.path().to_str().unwrap())),
            ("PULP_PR_WORKFLOW", Some("")),
        ]);
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("PR workflow: manual (config:pr.workflow)"));
        assert!(s.contains("Shipyard tracking: disabled by pr.workflow=manual"));
        assert!(s.contains("Import design defaults:"));
    }

    #[test]
    fn status_reports_invalid_pr_workflow_from_env() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let _workflow = EnvVarGuard::set("PULP_PR_WORKFLOW", "subversion");
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("PR workflow: invalid (env:PULP_PR_WORKFLOW)"));
        assert!(s.contains("pr.workflow must be one of: shipyard, github, manual"));
    }

    #[test]
    fn status_source_tree_reports_github_pr_workflow_from_env() {
        let td = tempfile::tempdir().unwrap();
        source_tree_fixture(td.path());
        let _workflow = EnvVarGuard::set("PULP_PR_WORKFLOW", "github");
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("PR workflow: github (env:PULP_PR_WORKFLOW)"));
        assert!(s.contains("GitHub CLI:"));
        assert!(s.contains("Shipyard tracking: disabled by pr.workflow=github"));
    }

    #[test]
    fn status_standalone_reports_project_owned_pr_workflow() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("pulp.toml"), "sdk_version = \"9.9.9\"\n").unwrap();
        let _workflow = EnvVarGuard::set("PULP_PR_WORKFLOW", "manual");
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };

        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("PR workflow: project-owned (Pulp source ship flow not active)"));
    }

    #[test]
    fn status_omits_branch_line_when_git_probe_misses() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("pulp.toml"), "").unwrap();
        let probe = StubGitProbe {
            branch: None,
            commit: None,
        };
        let mut out = Vec::new();
        status_with(td.path(), &probe, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(!s.contains("Branch:"));
        assert!(!s.contains("Commit:"));
    }

    #[test]
    fn cache_status_reports_empty_inventory() {
        let td = tempfile::tempdir().unwrap();
        let mut out = Vec::new();
        cache_with_home(&CacheSub::Status, td.path(), false, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("SDKs: none cached"));
        assert!(s.contains("Assets: none cached"));
    }

    #[test]
    fn cache_status_sizes_a_directory_by_its_files() {
        let td = tempfile::tempdir().unwrap();
        let probe = td.path().join("cache").join("browser-probe");
        std::fs::create_dir_all(probe.join("profile")).unwrap();
        std::fs::write(td.path().join("cache").join("top.bin"), [0u8; 10]).unwrap();
        std::fs::write(probe.join("probe.bin"), [0u8; 1536]).unwrap();
        std::fs::write(probe.join("profile").join("state.bin"), [0u8; 1536]).unwrap();
        let mut out = Vec::new();
        cache_with_home(&CacheSub::Status, td.path(), false, &mut out).unwrap();
        let s = String::from_utf8(out).unwrap();
        assert!(s.contains("browser-probe/ (3 KB)"), "{s}");
        assert!(s.contains("top.bin (10 B)"), "{s}");
        let mut out = Vec::new();
        cache_with_home(&CacheSub::Status, td.path(), true, &mut out).unwrap();
        let body: serde_json::Value = serde_json::from_slice(&out).unwrap();
        let bytes: Vec<u64> = body["assets"]
            .as_array()
            .unwrap()
            .iter()
            .map(|a| a["bytes"].as_u64().unwrap())
            .collect();
        assert_eq!(bytes, vec![3072, 10]);
    }

    #[test]
    fn cache_clean_removes_cache_dir() {
        let td = tempfile::tempdir().unwrap();
        let cache = td.path().join("cache");
        std::fs::create_dir_all(&cache).unwrap();
        std::fs::write(cache.join("thing.bin"), b"x").unwrap();
        let mut out = Vec::new();
        cache_with_home(&CacheSub::Clean, td.path(), true, &mut out).unwrap();
        assert!(!cache.exists());
    }

    #[test]
    fn cache_fetch_is_stubbed() {
        let _guard = EnvVarGuard::set(crate::fallthrough::DISABLE_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let mut out = Vec::new();
        let err = cache_with_home(
            &CacheSub::Fetch("skia".to_owned()),
            td.path(),
            false,
            &mut out,
        )
        .unwrap_err();
        assert!(matches!(err, CliError::BadUsage(_)));
    }

    // ── orchestrate parse + run_cmd coverage ──────────────────────

    #[test]
    fn parse_run_args_handles_no_args_returns_default() {
        let r = parse_run_args(&[]);
        assert!(r.target_name.is_empty());
        assert!(r.user_pass_through.is_empty());
        assert_eq!(r.frames, 1);
        assert!(!r.headless);
        assert!(!r.watch);
    }

    #[test]
    fn parse_run_args_unknown_flags_route_to_pass_through() {
        // #914 contract: unknown flags before `--` land in
        // user_pass_through (the legacy parser dropped them, which
        // silently mangled user invocations). The first non-flag
        // positional still wins as the target; everything after `--`
        // is verbatim.
        let r = parse_run_args(&[
            "--build-dir".to_owned(),
            "build".to_owned(),
            "--".to_owned(),
            "--user-flag".to_owned(),
            "argv".to_owned(),
        ]);
        assert_eq!(r.target_name, "build");
        assert_eq!(
            r.user_pass_through,
            vec![
                "--build-dir".to_owned(),
                "--user-flag".to_owned(),
                "argv".to_owned()
            ]
        );
    }

    #[test]
    fn parse_run_args_first_positional_wins() {
        let r = parse_run_args(&["first".to_owned(), "second".to_owned(), "third".to_owned()]);
        // First positional wins as target; subsequent positionals
        // land in user_pass_through to match the C++ parser.
        assert_eq!(r.target_name, "first");
        assert_eq!(
            r.user_pass_through,
            vec!["second".to_owned(), "third".to_owned()]
        );
    }

    #[test]
    fn run_help_advertises_live_audio_flags() {
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&["--help".to_owned()]);

        let rc = run_cmd(Path::new("."), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        assert!(spawner.calls.borrow().is_empty());
        let help = String::from_utf8(out).unwrap();
        assert!(!help.contains("--inspect"));
        assert!(help.contains("--audio-inspector"));
        assert!(help.contains("--audio-probe-json"));
        assert!(help.contains("--audio-scope-json"));
        assert!(help.contains("--audio-capture-wav"));
        assert!(help.contains("--audio-capture-frames"));
        assert!(help.contains("PULP_RUN_AUDIO_NOTICE=0"));
    }

    #[test]
    fn run_cmd_prints_live_audio_notice() {
        let _guard = EnvVarGuard::unset("PULP_RUN_AUDIO_NOTICE");
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        make_run_binary(&proj, "my-app");
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&[
            "my-app".to_owned(),
            "--audio-probe-json".to_owned(),
            "probe.json".to_owned(),
        ]);

        let rc = run_cmd(td.path(), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let stdout = String::from_utf8(out).unwrap();
        assert!(stdout.contains("Notice: launching a standalone may activate"));
        assert!(stdout.contains("headless hides UI but does not guarantee silence"));
        assert!(stdout.contains("PULP_RUN_AUDIO_NOTICE=0"));
        assert!(stdout.contains("Launching my-app (headless)"));
    }

    #[test]
    fn run_cmd_honors_live_audio_notice_opt_out() {
        let _guard = EnvVarGuard::set("PULP_RUN_AUDIO_NOTICE", "0");
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        make_run_binary(&proj, "my-app");
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&[
            "my-app".to_owned(),
            "--audio-probe-json".to_owned(),
            "probe.json".to_owned(),
        ]);

        let rc = run_cmd(td.path(), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let stdout = String::from_utf8(out).unwrap();
        assert!(!stdout.contains("Notice: launching a standalone"));
        assert!(stdout.contains("Launching my-app (headless)"));
    }

    #[test]
    fn run_cmd_forwards_audio_probe_json_without_default_screenshot() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        let binary = make_run_binary(&proj, "my-app");
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&[
            "my-app".to_owned(),
            "--audio-probe-json".to_owned(),
            "probe.json".to_owned(),
        ]);

        let rc = run_cmd(td.path(), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 1);
        let call = &calls[0];
        assert_eq!(call.program, binary.to_string_lossy());
        assert_eq!(
            call.args,
            vec![
                "--headless".to_owned(),
                "--audio-probe-json".to_owned(),
                "probe.json".to_owned()
            ]
        );
        assert!(call
            .envs
            .contains(&("PULP_HEADLESS".to_owned(), "1".to_owned())));
        assert!(call
            .envs
            .contains(&("PULP_AUDIO_PROBE_JSON".to_owned(), "probe.json".to_owned())));
        assert!(!call.envs.iter().any(|(key, _)| key == "PULP_SCREENSHOT"));
        let stdout = String::from_utf8(out).unwrap();
        assert!(stdout.contains("Launching my-app (headless)"));
        assert!(!stdout.contains(".png"));
    }

    #[test]
    fn run_cmd_forwards_audio_scope_json_env_and_args() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        make_run_binary(&proj, "scope-app");
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&[
            "scope-app".to_owned(),
            "--audio-scope-json=scope.json".to_owned(),
            "--audio-scope-window=4096".to_owned(),
            "--audio-scope-trigger".to_owned(),
            "raw".to_owned(),
            "--audio-scope-channel".to_owned(),
            "1".to_owned(),
        ]);

        let rc = run_cmd(td.path(), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        let call = &calls[0];
        assert_eq!(
            call.args,
            vec![
                "--headless".to_owned(),
                "--audio-scope-json".to_owned(),
                "scope.json".to_owned(),
                "--audio-scope-window".to_owned(),
                "4096".to_owned(),
                "--audio-scope-trigger".to_owned(),
                "raw".to_owned(),
                "--audio-scope-channel".to_owned(),
                "1".to_owned(),
            ]
        );
        for pair in [
            ("PULP_HEADLESS", "1"),
            ("PULP_AUDIO_SCOPE_JSON", "scope.json"),
            ("PULP_AUDIO_SCOPE_WINDOW", "4096"),
            ("PULP_AUDIO_SCOPE_TRIGGER", "raw"),
            ("PULP_AUDIO_SCOPE_CHANNEL", "1"),
        ] {
            assert!(call.envs.contains(&(pair.0.to_owned(), pair.1.to_owned())));
        }
    }

    #[test]
    fn run_cmd_forwards_audio_capture_wav_without_default_screenshot() {
        let td = tempfile::tempdir().unwrap();
        let proj = standalone_project(td.path());
        configure_build(&proj);
        make_run_binary(&proj, "capture-app");
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let mut out = Vec::new();
        let args = parse_run_args(&[
            "capture-app".to_owned(),
            "--audio-capture-wav".to_owned(),
            "capture.wav".to_owned(),
            "--audio-capture-frames=2048".to_owned(),
        ]);

        let rc = run_cmd(td.path(), &args, &spawner, &mut out).unwrap();

        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        let call = &calls[0];
        assert_eq!(
            call.args,
            vec![
                "--headless".to_owned(),
                "--audio-capture-wav".to_owned(),
                "capture.wav".to_owned(),
                "--audio-capture-frames".to_owned(),
                "2048".to_owned(),
            ]
        );
        for pair in [
            ("PULP_HEADLESS", "1"),
            ("PULP_AUDIO_CAPTURE_WAV", "capture.wav"),
            ("PULP_AUDIO_CAPTURE_WAV_FRAMES", "2048"),
        ] {
            assert!(call.envs.contains(&(pair.0.to_owned(), pair.1.to_owned())));
        }
        assert!(!call.envs.iter().any(|(key, _)| key == "PULP_SCREENSHOT"));
        let stdout = String::from_utf8(out).unwrap();
        assert!(stdout.contains("Launching capture-app (headless)"));
        assert!(!stdout.contains(".png"));
    }

    #[test]
    fn parse_cache_sub_no_args_returns_help() {
        assert!(matches!(parse_cache_sub(&[]).unwrap(), CacheSub::Help));
    }

    #[test]
    fn parse_cache_sub_help_aliases() {
        for h in &["help", "--help", "-h"] {
            assert!(matches!(
                parse_cache_sub(&[(*h).to_owned()]).unwrap(),
                CacheSub::Help
            ));
        }
    }

    #[test]
    fn parse_cache_sub_status_clean() {
        assert!(matches!(
            parse_cache_sub(&["status".to_owned()]).unwrap(),
            CacheSub::Status
        ));
        assert!(matches!(
            parse_cache_sub(&["clean".to_owned()]).unwrap(),
            CacheSub::Clean
        ));
    }

    #[test]
    fn parse_cache_sub_rejects_extra_args_for_single_word_commands() {
        let status = parse_cache_sub(&["status".to_owned(), "extra".to_owned()]).unwrap_err();
        assert!(matches!(
            status,
            CliError::BadUsage(msg) if msg.contains("Unexpected cache status argument: extra")
        ));

        let clean = parse_cache_sub(&["clean".to_owned(), "extra".to_owned()]).unwrap_err();
        assert!(matches!(
            clean,
            CliError::BadUsage(msg) if msg.contains("Unexpected cache clean argument: extra")
        ));
    }

    #[test]
    fn parse_cache_sub_fetch_with_and_without_asset() {
        match parse_cache_sub(&["fetch".to_owned(), "skia".to_owned()]).unwrap() {
            CacheSub::Fetch(a) => assert_eq!(a, "skia"),
            other => panic!("expected Fetch, got {other:?}"),
        }
        match parse_cache_sub(&["fetch".to_owned()]).unwrap() {
            CacheSub::Fetch(a) => assert!(a.is_empty()),
            other => panic!("expected Fetch with empty asset, got {other:?}"),
        }
    }

    #[test]
    fn parse_cache_sub_fetch_rejects_extra_arg() {
        let err = parse_cache_sub(&["fetch".to_owned(), "skia".to_owned(), "extra".to_owned()])
            .unwrap_err();
        assert!(matches!(
            err,
            CliError::BadUsage(msg) if msg.contains("Unexpected cache fetch argument: extra")
        ));
    }

    #[test]
    fn parse_cache_sub_unknown_errors() {
        let err = parse_cache_sub(&["nonsense".to_owned()]).unwrap_err();
        assert!(matches!(err, CliError::UnknownSubcommand));
    }

    #[test]
    fn parse_build_args_default_is_empty() {
        let p = parse_build_args(&[]);
        assert!(!p.test);
        assert!(!p.watch);
        assert!(p.passthrough.is_empty());
    }

    #[test]
    fn count_sources_returns_zero_for_empty_root() {
        let td = tempfile::tempdir().unwrap();
        let (cpp, hpp) = count_sources(td.path());
        assert_eq!(cpp, 0);
        assert_eq!(hpp, 0);
    }

    #[test]
    fn count_sources_finds_cpp_and_hpp_files() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("a.cpp"), "").unwrap();
        std::fs::write(td.path().join("b.cc"), "").unwrap();
        std::fs::write(td.path().join("c.h"), "").unwrap();
        std::fs::write(td.path().join("d.hpp"), "").unwrap();
        std::fs::write(td.path().join("ignored.txt"), "").unwrap();
        let (cpp, hpp) = count_sources(td.path());
        // Both .cpp + .cc should count toward "cpp"; .h + .hpp toward
        // "hpp". The exact split isn't part of the contract — what
        // matters is that the function returns positive counts and
        // doesn't include unrelated extensions.
        assert!(cpp >= 1);
        assert!(hpp >= 1);
        assert!(cpp + hpp <= 4, "should have ignored .txt");
    }

    #[test]
    fn count_tests_returns_zero_for_empty_dir() {
        let td = tempfile::tempdir().unwrap();
        assert_eq!(count_tests(td.path()), 0);
    }

    #[test]
    fn count_tests_counts_test_prefixed_files() {
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("test_one.cpp"), "").unwrap();
        std::fs::write(td.path().join("test_two.cpp"), "").unwrap();
        std::fs::write(td.path().join("not_a_test.cpp"), "").unwrap();
        // Only files matching the `test_*` convention should count.
        let n = count_tests(td.path());
        assert!(n >= 2, "expected at least 2 test_* files, got {n}");
    }

    // ── focused builds ────────────────────────────────────────────────

    /// A configured Pulp source checkout that ships the affected-target
    /// selector, with a codemodel reply already recorded and a canned
    /// selection the (recording) selector run leaves in place.
    fn focused_source_tree(root: &Path, selection_json: &str) -> ActiveProject {
        source_tree_fixture(root);
        write_setup_scripts(root);
        std::fs::create_dir_all(root.join("tools/scripts")).unwrap();
        std::fs::write(
            root.join(affected::SCRIPT_RELATIVE),
            "#!/usr/bin/env python3\n",
        )
        .unwrap();
        std::fs::create_dir_all(root.join("external/vst3sdk/pluginterfaces")).unwrap();
        let proj = ActiveProject::new(root.to_path_buf(), false);
        std::fs::create_dir_all(&proj.build_dir).unwrap();
        std::fs::write(
            proj.build_dir.join("CMakeCache.txt"),
            format!(
                "CMAKE_HOME_DIRECTORY:INTERNAL={}\n\
                 PULP_CHECKOUT_DEPENDENCY_CONTRACT:INTERNAL=fixture-contract-v1\n\
                 PULP_REQUIRE_CHECKOUT_DEPENDENCIES:BOOL=ON\n\
                 PULP_HAS_VST3:INTERNAL=TRUE\n\
                 PULP_CHECKOUT_REQUIRES_AUSDK:INTERNAL=FALSE\n",
                root.display()
            ),
        )
        .unwrap();
        let reply = proj.build_dir.join(".cmake/api/v1/reply");
        std::fs::create_dir_all(&reply).unwrap();
        std::fs::write(reply.join("index-fixture.json"), "{}").unwrap();
        let dir = affected::write_dir(&proj.build_dir);
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("selection.json"), selection_json).unwrap();
        std::fs::write(dir.join("tests.txt"), "Knob value clamping\n").unwrap();
        proj
    }

    const FOCUSED_SELECTION: &str = r#"{"mode":"focused","reason":"targets owning the diff","banner":"FOCUSED: building 2/1708 targets affected by your diff - run 'pulp build --all' before opening a PR","targets":["pulp-view-core","pulp-test-widgets"],"tests":["Knob value clamping"],"total_targets":1708,"total_tests":22368}"#;
    const ALL_SELECTION: &str = r#"{"mode":"all","reason":"build system changed: CMakeLists.txt","banner":"FULL: building all 1708 targets (build system changed: CMakeLists.txt)","targets":[],"tests":[],"total_targets":1708,"total_tests":22368}"#;

    fn target_args(inv: &Invocation) -> Vec<String> {
        let mut out = Vec::new();
        let mut take = false;
        for a in &inv.args {
            if a == "--target" {
                take = true;
                continue;
            }
            if take && !a.starts_with('-') {
                out.push(a.clone());
            } else {
                take = false;
            }
        }
        out
    }

    #[test]
    fn source_tree_build_focuses_on_affected_targets_by_default() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2, "selector then build: {calls:?}");
        assert_eq!(calls[0].program, "python3");
        assert!(calls[0]
            .args
            .iter()
            .any(|a| a.ends_with("affected_targets.py")));
        assert_eq!(calls[1].program, "cmake");
        assert_eq!(
            target_args(&calls[1]),
            vec!["pulp-view-core", "pulp-test-widgets"]
        );
        let text = String::from_utf8(out).unwrap();
        assert!(text.contains("FOCUSED: building 2/1708 targets"), "{text}");
        assert!(text.contains("pulp build --all"), "{text}");
        assert!(proj.build_dir.join(affected::QUERY_RELATIVE).is_file());
    }

    /// A checkout carrying the real shared recorder, and a fake `shipyard`
    /// that writes the argv it was given, one arg per line.
    #[cfg(unix)]
    fn with_recorder(proj: &ActiveProject, td: &Path) -> (PathBuf, PathBuf) {
        use std::os::unix::fs::PermissionsExt;
        let real = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../..")
            .join(crate::build_metrics::RECORDER_RELATIVE);
        let dest = proj.root.join(crate::build_metrics::RECORDER_RELATIVE);
        std::fs::create_dir_all(dest.parent().unwrap()).unwrap();
        std::fs::copy(&real, &dest).unwrap();
        let bin = td.join("fakebin");
        std::fs::create_dir_all(&bin).unwrap();
        let sy = bin.join("shipyard");
        // Only a `metrics record` call is the recorder's; anything else (a
        // concurrent test's `shipyard --version` probe that inherited this
        // PATH) must not overwrite the record under test.
        std::fs::write(
            &sy,
            "#!/bin/sh\n[ \"$1\" = metrics ] || exit 0\nsleep \"${SHIPYARD_STUB_DELAY:-0}\"\n\
             printf '%s\\n' \"$@\" > \"$SHIPYARD_ARGS_OUT.tmp.$$\" && mv \"$SHIPYARD_ARGS_OUT.tmp.$$\" \"$SHIPYARD_ARGS_OUT\"\n",
        )
        .unwrap();
        std::fs::set_permissions(&sy, std::fs::Permissions::from_mode(0o755)).unwrap();
        (bin, td.join("shipyard-args.txt"))
    }

    #[cfg(unix)]
    fn recorded_args(out: &Path) -> Vec<String> {
        // The recorder backgrounds the shipyard call and returns at once, so
        // wait for a complete record: the stub renames it into place, and a
        // complete one always carries --exit-code and --duration-ms.
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(30);
        while std::time::Instant::now() < deadline {
            if let Ok(text) = std::fs::read_to_string(out) {
                let args: Vec<String> = text.lines().map(str::to_owned).collect();
                if args.iter().any(|a| a == "--exit-code") && args.iter().any(|a| a == "--duration-ms") {
                    return args;
                }
            }
            std::thread::sleep(std::time::Duration::from_millis(50));
        }
        Vec::new()
    }

    #[cfg(unix)]
    fn flag<'a>(args: &'a [String], name: &str) -> &'a str {
        let i = args.iter().position(|a| a == name).unwrap_or_else(|| panic!("{name} missing: {args:?}"));
        &args[i + 1]
    }

    #[cfg(unix)]
    #[test]
    fn focused_build_is_recorded_through_the_shared_recorder() {
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        let (bin, out_file) = with_recorder(&proj, td.path());
        let path = format!("{}:/usr/bin:/bin", bin.display());
        let out_str = out_file.to_string_lossy().into_owned();
        let _guard = EnvVarGuard::set_many(&[
            (affected::FOCUS_ENV, Some("1")),
            ("PATH", Some(&path)),
            ("SHIPYARD_ARGS_OUT", Some(&out_str)),
            ("PULP_BUILD_METRICS", None),
            ("PULP_BUILD_JOBS", Some("5")),
            ("SHIPYARD_STUB_DELAY", Some("12")),
        ]);
        let spawner = RecordingSpawner::with_codes(vec![0, 7]);
        let mut out = Vec::new();
        let started = std::time::Instant::now();
        let rc = build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let elapsed = started.elapsed();
        assert_eq!(rc, 7, "a recorded build keeps its own exit status");
        // The stub shipyard takes 12 s to record, so returning well inside
        // that proves the build did not wait for it, with room for a loaded
        // host; a fixed 2 s bound on an instant stub flaked under load.
        assert!(elapsed < std::time::Duration::from_secs(10), "{elapsed:?}");
        let args = recorded_args(&out_file);
        assert_eq!(
            &args[..6],
            ["metrics", "record", "--project", "pulp", "--job", "governed-build"],
            "{args:?}"
        );
        assert_eq!(flag(&args, "--target"), "local-build/focused");
        assert_eq!(
            flag(&args, "--workflow"),
            "targets:2/1708:pulp-view-core,pulp-test-widgets"
        );
        assert_eq!(flag(&args, "--provider"), "pulp-cli");
        assert_eq!(flag(&args, "--profile"), "j5");
        assert_eq!(flag(&args, "--routing-decision"), "inherited");
        assert_eq!(flag(&args, "--status"), "failure");
        assert_eq!(flag(&args, "--exit-code"), "7");
        assert!(flag(&args, "--duration-ms").parse::<u64>().is_ok(), "{args:?}");
    }

    #[cfg(unix)]
    #[test]
    fn full_build_records_all_and_the_opt_out_records_nothing() {
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        let (bin, out_file) = with_recorder(&proj, td.path());
        let path = format!("{}:/usr/bin:/bin", bin.display());
        let out_str = out_file.to_string_lossy().into_owned();
        {
            let _guard = EnvVarGuard::set_many(&[
                (affected::FOCUS_ENV, Some("1")),
                ("PATH", Some(&path)),
                ("SHIPYARD_ARGS_OUT", Some(&out_str)),
                ("PULP_BUILD_METRICS", Some("0")),
                ("PULP_BUILD_JOBS", Some("5")),
            ]);
            let args = parse_build_args(&["--all".to_owned()]);
            build_with(&proj, &args, &RecordingSpawner::ok(), &mut Vec::new()).unwrap();
            std::thread::sleep(std::time::Duration::from_millis(300));
            assert!(!out_file.exists(), "PULP_BUILD_METRICS=0 must record nothing");
        }
        let _guard = EnvVarGuard::set_many(&[
            (affected::FOCUS_ENV, Some("1")),
            ("PATH", Some(&path)),
            ("SHIPYARD_ARGS_OUT", Some(&out_str)),
            ("PULP_BUILD_METRICS", None),
            ("PULP_BUILD_JOBS", Some("5")),
        ]);
        let args = parse_build_args(&["--all".to_owned()]);
        build_with(&proj, &args, &RecordingSpawner::ok(), &mut Vec::new()).unwrap();
        let recorded = recorded_args(&out_file);
        assert_eq!(flag(&recorded, "--target"), "local-build/all");
        assert_eq!(flag(&recorded, "--workflow"), "targets:all");
        assert_eq!(flag(&recorded, "--status"), "success");
    }

    #[test]
    fn source_tree_build_all_skips_the_selector() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = parse_build_args(&["--all".to_owned()]);
        assert!(args.all);
        assert!(args.passthrough.is_empty());
        let rc = build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 1, "{calls:?}");
        assert_eq!(calls[0].program, "cmake");
        assert!(target_args(&calls[0]).is_empty());
        assert!(!String::from_utf8(out).unwrap().contains("FOCUSED"));
    }

    #[test]
    fn explicit_target_and_env_opt_out_skip_the_selector() {
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        {
            let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            let args = parse_build_args(&["--target".to_owned(), "pulp-cli".to_owned()]);
            build_with(&proj, &args, &spawner, &mut out).unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 1);
            assert_eq!(target_args(&calls[0]), vec!["pulp-cli"]);
        }
        {
            let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "0");
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 1);
            assert!(target_args(&calls[0]).is_empty());
        }
    }

    #[test]
    fn selector_all_verdict_builds_everything_and_says_why() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), ALL_SELECTION);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 2);
        assert!(target_args(&calls[1]).is_empty());
        let text = String::from_utf8(out).unwrap();
        assert!(
            text.contains("FULL: building all 1708 targets (build system changed"),
            "{text}"
        );
    }

    #[test]
    fn missing_codemodel_reply_configures_once_before_focusing() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        std::fs::remove_dir_all(proj.build_dir.join(".cmake/api/v1/reply")).unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        // The one-time configure takes the ordinary source-checkout path, so
        // the dependency bootstrap runs first (a no-op when pins are ready).
        assert_eq!(
            calls.len(),
            4,
            "bootstrap, configure, selector, build: {calls:?}"
        );
        assert!(calls[0].args.iter().any(|a| a == "--deps-only"));
        assert_eq!(calls[1].program, "cmake");
        assert!(calls[1].args.iter().any(|a| a == "-B"));
        assert_eq!(calls[2].program, "python3");
        assert_eq!(
            target_args(&calls[3]),
            vec!["pulp-view-core", "pulp-test-widgets"]
        );
        assert!(String::from_utf8(out).unwrap().contains("Configuring once"));
    }

    #[test]
    fn seed_build_flag_parses_auto_and_explicit_donor() {
        let a = parse_build_args(&["--seed-build".to_owned()]);
        assert_eq!(a.seed_build.as_deref(), Some(SEED_AUTO));
        assert!(a.passthrough.is_empty(), "--seed-build must not reach cmake --build");
        let b = parse_build_args(&["--seed-build=/wt/other".to_owned()]);
        assert_eq!(b.seed_build.as_deref(), Some("/wt/other"));
        let c = parse_build_args(&["--seed-build=1".to_owned()]);
        assert_eq!(c.seed_build.as_deref(), Some(SEED_AUTO));
        assert!(parse_build_args(&[]).seed_build.is_none());
    }

    fn seed_calls(calls: &[Invocation]) -> Vec<Invocation> {
        calls
            .iter()
            .filter(|c| c.program == "python3" && c.args.iter().any(|a| a.ends_with(SEED_SCRIPT_RELATIVE)))
            .cloned()
            .collect()
    }

    #[test]
    fn seed_build_runs_the_script_before_the_first_configure() {
        // One guard: EnvVarGuard holds a process-wide lock, so a second
        // guard in the same test would wait on the first forever.
        let _env = EnvVarGuard::set_many(&[
            (affected::FOCUS_ENV, Some("0")),
            ("PULP_BUILD_TYPE", Some("Debug")),
        ]);
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        std::fs::remove_dir_all(&proj.build_dir).unwrap();
        std::fs::write(td.path().join(SEED_SCRIPT_RELATIVE), "#!/usr/bin/env python3\n").unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = parse_build_args(&["--seed-build".to_owned(), "--examples".to_owned()]);
        build_with(&proj, &args, &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        let seeds = seed_calls(&calls);
        assert_eq!(seeds.len(), 1, "{calls:?}");
        // A fresh worktree's dependency links must exist before the seed plans
        // against them, and the bootstrap then runs only once.
        let setup_calls: Vec<_> = calls
            .iter()
            .enumerate()
            .filter(|(_, c)| c.args.iter().any(|a| a == "--deps-only"))
            .map(|(i, _)| i)
            .collect();
        assert_eq!(setup_calls, [0], "dependencies first, exactly once: {calls:?}");
        assert_eq!(calls[1].program, "python3", "seeding before any configure: {calls:?}");
        let a = &seeds[0].args;
        let after = |flag: &str| a.iter().position(|x| x == flag).map(|i| a[i + 1].clone());
        assert_eq!(after("--from").as_deref(), Some(SEED_AUTO));
        assert_eq!(after("--to").as_deref(), Some(proj.root.to_string_lossy().as_ref()));
        assert_eq!(after("--build-dir").as_deref(), Some("build"));
        assert_eq!(after("--build-type").as_deref(), Some("Debug"));
        assert_eq!(after("--examples").as_deref(), Some("on"));
        // The recording spawner created no cache, so the ordinary configure follows.
        assert!(calls.iter().any(|c| c.program == "cmake" && c.args.iter().any(|x| x == "-B")));
        let text = String::from_utf8(out).unwrap();
        assert!(text.contains("Seeding"), "{text}");
    }

    #[test]
    fn seed_build_declining_falls_back_to_configure() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "0");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        std::fs::remove_dir_all(&proj.build_dir).unwrap();
        std::fs::write(td.path().join(SEED_SCRIPT_RELATIVE), "#!/usr/bin/env python3\n").unwrap();
        let spawner = RecordingSpawner::with_codes(vec![0, SEED_UNSUPPORTED_RC, 0]);
        let mut out = Vec::new();
        let args = parse_build_args(&["--seed-build=/nowhere".to_owned()]);
        let rc = build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert_eq!(rc, 0);
        let calls = spawner.calls.borrow();
        assert_eq!(seed_calls(&calls).len(), 1);
        let setups = calls.iter().filter(|c| c.args.iter().any(|a| a == "--deps-only")).count();
        assert_eq!(setups, 1, "the fallback configure must not bootstrap again: {calls:?}");
        assert!(calls.iter().any(|c| c.program == "cmake" && c.args.iter().any(|x| x == "-B")));
        assert!(String::from_utf8(out).unwrap().contains("configuring from scratch"));
    }

    #[test]
    fn standalone_build_without_an_installed_sdk_refuses_instead_of_configuring() {
        // No SDK under PULP_HOME and no pulp-cpp delegate: the build must stop
        // with the delegation error rather than configure without a prefix,
        // which would let find_package(Pulp) pick up any Pulp on the search path.
        let home = tempfile::tempdir().unwrap();
        let _guard = EnvVarGuard::set_many(&[
            (affected::FOCUS_ENV, Some("0")),
            (crate::fallthrough::DISABLE_ENV, Some("1")),
            ("PULP_HOME", Some(home.path().to_str().unwrap())),
        ]);
        let td = tempfile::tempdir().unwrap();
        std::fs::write(td.path().join("CMakeLists.txt"), "project(x)\n").unwrap();
        std::fs::write(td.path().join("pulp.toml"), "sdk_version = \"9.8.7\"\n").unwrap();
        let standalone = ActiveProject::new(td.path().to_path_buf(), true);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let err = build_with(&standalone, &BuildArgs::default(), &spawner, &mut out)
            .expect_err("a standalone build with no installed SDK must not proceed");
        assert!(matches!(err, CliError::BadUsage(_)), "{err:?}");
        assert!(
            spawner.calls.borrow().iter().all(|c| c.program != "cmake"),
            "cmake ran without an SDK prefix: {:?}",
            spawner.calls.borrow()
        );
    }

    #[test]
    fn seed_build_skips_an_existing_build_dir_and_standalone_projects() {
        // The standalone half configures; its SDK lookup is answered by an SDK
        // installed under this test's PULP_HOME, not by the host.
        let home = tempfile::tempdir().unwrap();
        crate::test_support::fake_installed_sdk(
            home.path(),
            &crate::build_info::cli_version_string(),
        );
        let _guard = EnvVarGuard::set_many(&[
            (affected::FOCUS_ENV, Some("0")),
            ("PULP_HOME", Some(home.path().to_str().unwrap())),
        ]);
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        std::fs::write(td.path().join(SEED_SCRIPT_RELATIVE), "#!/usr/bin/env python3\n").unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = parse_build_args(&["--seed-build".to_owned()]);
        build_with(&proj, &args, &spawner, &mut out).unwrap();
        assert!(seed_calls(&spawner.calls.borrow()).is_empty(), "existing build dir must not be seeded");
        assert!(String::from_utf8(out).unwrap().contains("already exists"));

        let td2 = tempfile::tempdir().unwrap();
        std::fs::write(td2.path().join("CMakeLists.txt"), "project(x)\n").unwrap();
        let standalone = ActiveProject::new(td2.path().to_path_buf(), true);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&standalone, &args, &spawner, &mut out).unwrap();
        assert!(seed_calls(&spawner.calls.borrow()).is_empty());
    }

    #[test]
    fn seed_build_env_opts_in_without_the_flag() {
        let _env = EnvVarGuard::set_many(&[(affected::FOCUS_ENV, Some("0")), (SEED_ENV, Some("1"))]);
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        std::fs::remove_dir_all(&proj.build_dir).unwrap();
        std::fs::write(td.path().join(SEED_SCRIPT_RELATIVE), "#!/usr/bin/env python3\n").unwrap();
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        build_with(&proj, &BuildArgs::default(), &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        let seeds = seed_calls(&calls);
        assert_eq!(seeds.len(), 1, "{calls:?}");
        let a = &seeds[0].args;
        let i = a.iter().position(|x| x == "--from").unwrap();
        assert_eq!(a[i + 1], SEED_AUTO);
    }

    #[test]
    fn build_test_runs_only_the_selected_tests() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        let spawner = RecordingSpawner::ok();
        let mut out = Vec::new();
        let args = parse_build_args(&["--test".to_owned()]);
        build_with(&proj, &args, &spawner, &mut out).unwrap();
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 3);
        assert_eq!(calls[2].program, "ctest");
        let tests_file = affected::tests_file(&proj.build_dir)
            .to_string_lossy()
            .into_owned();
        assert!(calls[2].args.iter().any(|a| a == "--tests-from-file"));
        assert!(calls[2].args.iter().any(|a| *a == tests_file));
        assert!(String::from_utf8(out)
            .unwrap()
            .contains("FOCUSED: running 1/22368 tests"));
    }

    #[test]
    fn test_command_focuses_by_default_and_runs_everything_with_all() {
        let _guard = EnvVarGuard::set(affected::FOCUS_ENV, "1");
        let td = tempfile::tempdir().unwrap();
        let proj = focused_source_tree(td.path(), FOCUSED_SELECTION);
        {
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            test_with(&proj, &[], &spawner, &mut out).unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 2, "{calls:?}");
            assert_eq!(calls[0].program, "python3");
            assert_eq!(calls[1].program, "ctest");
            assert!(calls[1].args.iter().any(|a| a == "--tests-from-file"));
        }
        {
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            test_with(&proj, &["--all".to_owned()], &spawner, &mut out).unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 1);
            assert_eq!(calls[0].program, "ctest");
            assert!(!calls[0].args.iter().any(|a| a == "--all"));
            assert!(!calls[0].args.iter().any(|a| a == "--tests-from-file"));
        }
        {
            let spawner = RecordingSpawner::ok();
            let mut out = Vec::new();
            test_with(
                &proj,
                &["-R".to_owned(), "Knob".to_owned()],
                &spawner,
                &mut out,
            )
            .unwrap();
            let calls = spawner.calls.borrow();
            assert_eq!(calls.len(), 1);
            assert!(calls[0].args.iter().any(|a| a == "-R"));
            assert!(!calls[0].args.iter().any(|a| a == "--tests-from-file"));
        }
    }
}
