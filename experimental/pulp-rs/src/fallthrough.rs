//! `pulp-cpp` fallthrough for Rust CLI delegate paths.
//!
//! # Why
//!
//! Rust owns the user-facing `pulp` binary, but several branches still
//! live on the C++ delegate:
//! network-heavy install paths (`sdk install`, `cache fetch skia`),
//! filesystem-watch loops (`build --watch`, `dev
//! --watch`, `design --watch`), interactive wizards (`create` default
//! mode), host-library work (`host`, `doctor android` / `doctor ios`),
//! `tool install` archive extraction, and the Shipyard-adjacent
//! `pr --native` path.
//!
//! Rather than duplicating those implementations in Rust, this module
//! lets the Rust `pulp` binary exec `pulp-cpp` for those branches. The
//! user sees a single CLI; internally we delegate the remaining C++
//! surfaces transparently.
//!
//! # Install layout
//!
//! 1. The C++ binary is installed as `pulp-cpp`.
//! 2. The Rust binary is installed as `pulp`.
//! 3. This module resolves `pulp-cpp` next to the running binary or
//!    on `PATH` and execs it with the original argv.
//!
//! # Recursion guard
//!
//! If `pulp-cpp` is missing and we fall back to a `pulp` lookup on
//! `PATH` (defensive — not the expected install layout), we **must**
//! guard against `pulp → pulp-cpp (missing) → pulp (this binary) →
//! …` infinite recursion. We do that with the `PULP_RS_FALLTHROUGH`
//! env marker: if set, the child knows it's already inside a
//! fallthrough and refuses to fall through again.
//!
//! # Opt-outs
//!
//! - `PULP_RS_NO_FALLTHROUGH=1` — disable delegation globally. The
//!   Rust binary prints its "not ported" message and exits 2 as it
//!   does in Rust-only sandboxes.
//! - `PULP_DEBUG=1` — print the resolved child + argv on stderr
//!   before exec.

use std::path::{Path, PathBuf};

use crate::error::{CliError, Result};
use crate::proc::{Invocation, Spawner, SystemSpawner};

/// Name of the C++ binary the wrapper delegates to. Configurable via
/// `PULP_RS_CPP_BINARY` for staging environments.
pub const DEFAULT_CPP_BINARY: &str = "pulp-cpp";

/// Env flag the child uses to detect that it was spawned by its own
/// Rust parent — if seen, the child must not recurse.
pub const RECURSION_GUARD_ENV: &str = "PULP_RS_FALLTHROUGH";

/// Env flag the user sets to disable fallthrough globally.
pub const DISABLE_ENV: &str = "PULP_RS_NO_FALLTHROUGH";

/// Env flag that promotes the debug trace (resolved binary + argv).
pub const DEBUG_ENV: &str = "PULP_DEBUG";

/// `CMake` target that produces the delegate in a source build. The
/// target is named `pulp-cli`; the file it emits is `pulp-cpp`, so a
/// build that skips this target leaves every delegated command
/// unrunnable.
pub const CPP_BUILD_TARGET: &str = "pulp-cli";

/// Delegate binary name in force for this process, honoring the
/// `PULP_RS_CPP_BINARY` override.
#[must_use]
pub fn configured_cpp_binary() -> String {
    std::env::var("PULP_RS_CPP_BINARY")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| DEFAULT_CPP_BINARY.to_owned())
}

/// stderr text for a command the CLI's own surface declares but
/// cannot run, because the delegate binary is missing or delegation
/// is switched off.
///
/// This is deliberately not the unknown-command suggester: the
/// command is real and correctly spelled, so a "Did you mean…?" line
/// names the command the user already typed and sends them hunting
/// for a typo that does not exist. Name the missing binary, where it
/// was looked for, and how to get it instead.
///
/// `searched` is the sibling path next to the running binary, when
/// one is resolvable.
#[must_use]
pub fn delegate_unavailable_hint(
    typed: &str,
    binary: &str,
    program: &str,
    searched: Option<&Path>,
    disabled: bool,
) -> String {
    use std::fmt::Write as _;
    let mut out = format!(
        "`{binary} {typed}` runs on the {program} delegate binary, which is unavailable.\n"
    );
    if disabled {
        let _ = writeln!(
            out,
            "Delegation is switched off by {DISABLE_ENV}; unset it to run `{binary} {typed}`."
        );
        return out;
    }
    match searched {
        Some(path) => {
            let _ = writeln!(
                out,
                "Looked for: {} — not found there, nor anywhere on PATH.",
                path.display()
            );
        }
        None => {
            let _ = writeln!(
                out,
                "No {program} was found beside `{binary}`, nor anywhere on PATH."
            );
        }
    }
    let _ = writeln!(
        out,
        "In a configured checkout, run `tools/ci/governed-build.sh cmake --build build --target {CPP_BUILD_TARGET}`."
    );
    let version = crate::build_info::baked_sdk_version().unwrap_or("X.Y.Z");
    let _ = writeln!(
        out,
        "For an installed release, run `{binary} upgrade --install --to {version}` with the Rust launcher or rerun the installer."
    );
    if crate::build_info::baked_sdk_version().is_none() {
        out.push_str(
            "Replace X.Y.Z with the intended release. This build has no release version.\n",
        );
    }
    out
}

/// Test seam — where does `pulp-cpp` live? Production resolution uses
/// `which`-style PATH walk; tests inject a stub via
/// [`delegate_with_resolver`].
pub trait BinaryResolver {
    /// Resolve `name` to an absolute path on PATH, or `None` when not
    /// found. Callers are responsible for checking
    /// `is_fallthrough_disabled()` first.
    fn resolve(&self, name: &str) -> Option<PathBuf>;
}

pub(crate) fn launcher_path() -> std::io::Result<PathBuf> {
    let path = std::env::current_exe()?;
    Ok(path.canonicalize().unwrap_or(path))
}

/// Production resolver — walks `PATH` env using the same logic
/// `execvp` would.
#[derive(Debug, Default, Clone, Copy)]
pub struct SystemResolver;

impl BinaryResolver for SystemResolver {
    fn resolve(&self, name: &str) -> Option<PathBuf> {
        if let Ok(self_exe) = launcher_path() {
            if let Some(dir) = self_exe.parent() {
                for sibling in executable_candidates(dir, name, cfg!(windows)) {
                    if is_file_executable(&sibling) {
                        return Some(sibling);
                    }
                }
                let source_build_dir = dir.join("tools").join("cli");
                for source_build_delegate in
                    executable_candidates(&source_build_dir, name, cfg!(windows))
                {
                    if is_file_executable(&source_build_delegate) {
                        return Some(source_build_delegate);
                    }
                }
            }
        }
        let path = std::env::var_os("PATH")?;
        for dir in std::env::split_paths(&path) {
            for candidate in executable_candidates(&dir, name, cfg!(windows)) {
                if is_file_executable(&candidate) {
                    return Some(candidate);
                }
            }
        }
        None
    }
}

fn executable_candidates(dir: &Path, name: &str, windows: bool) -> Vec<PathBuf> {
    let mut candidates = vec![dir.join(name)];
    if windows && !name.to_ascii_lowercase().ends_with(".exe") {
        candidates.push(dir.join(format!("{name}.exe")));
    }
    candidates
}

pub(crate) fn is_file_executable(path: &Path) -> bool {
    let Ok(md) = std::fs::metadata(path) else {
        return false;
    };
    if !md.is_file() {
        return false;
    }
    #[cfg(unix)]
    {
        // An execute bit for somebody else does not help this user.
        use std::os::unix::ffi::OsStrExt;
        std::ffi::CString::new(path.as_os_str().as_bytes())
            // SAFETY: the pointer is a valid C string for the whole call.
            .is_ok_and(|p| unsafe { libc::access(p.as_ptr(), libc::X_OK) } == 0)
    }
    #[cfg(not(unix))]
    {
        true
    }
}

/// Global opt-out read once. `PULP_RS_NO_FALLTHROUGH=1` disables
/// delegation; `PULP_RS_FALLTHROUGH=1` also disables it (recursion
/// guard — we're already inside a fallthrough).
#[must_use]
pub fn is_fallthrough_disabled() -> bool {
    std::env::var_os(DISABLE_ENV).is_some_and(|v| !v.is_empty())
        || std::env::var_os(RECURSION_GUARD_ENV).is_some_and(|v| !v.is_empty())
}

/// Keep version output machine-readable even when the installed audio
/// engine needs repair.
pub fn warn_if_mixed() {
    if let Some(reason) = crate::audio_pair::warning() {
        eprintln!("{reason}");
    }
}

/// Outcome of a fallthrough attempt.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Outcome {
    /// Child ran to completion; the contained exit code is what the
    /// Rust binary should return from `main`.
    Delegated(i32),
    /// Fallthrough is disabled via env. Callers should fall back to
    /// the "not ported" stub message.
    Disabled,
    /// No legacy binary was resolved on PATH. Callers should fall
    /// back to the "not ported" stub message.
    NotFound,
}

/// Delegate `argv` to the configured legacy binary. Convenience
/// wrapper that picks up the live `SystemResolver` + `SystemSpawner`.
///
/// # Errors
///
/// Propagates spawner failure (e.g. binary exists but can't be run
/// due to a permission error).
pub fn delegate(argv: &[String]) -> Result<Outcome> {
    delegate_with_debug(argv, &SystemResolver, &SystemSpawner, true)
}

/// Delegate without emitting the Rust wrapper's `PULP_DEBUG` trace. This is
/// reserved for observational machine-readable commands whose child process
/// still inherits the caller's environment unchanged.
pub fn delegate_silent(argv: &[String]) -> Result<Outcome> {
    delegate_with_debug(argv, &SystemResolver, &SystemSpawner, false)
}

/// Full-fat entry point — tests inject mock resolver + spawner so the
/// unit suite can cover every branch without touching a real child.
///
/// # Errors
///
/// Propagates spawner failure. `NotFound` / `Disabled` are returned
/// as `Ok` outcomes, not errors, because the caller may want to
/// render a specific "not ported" message instead.
#[allow(clippy::similar_names)] // `resolver` / `spawner` share a suffix;
                                // the narrower names read better
                                // than `bin_resolver` / `child_spawner`.
pub fn delegate_with<R: BinaryResolver, S: Spawner>(
    argv: &[String],
    resolver: &R,
    spawner: &S,
) -> Result<Outcome> {
    delegate_with_debug(argv, resolver, spawner, true)
}

fn delegate_with_debug<R: BinaryResolver, S: Spawner>(
    argv: &[String],
    resolver: &R,
    spawner: &S,
    emit_debug_trace: bool,
) -> Result<Outcome> {
    if is_fallthrough_disabled() {
        return Ok(Outcome::Disabled);
    }
    let program_name = configured_cpp_binary();
    let delegate = resolver.resolve(&program_name);
    if let Some(rc) = crate::audio_pair::check(argv, delegate.as_deref()) {
        return Ok(Outcome::Delegated(rc));
    }
    let Some(cpp_path) = delegate else {
        return Ok(Outcome::NotFound);
    };
    if emit_debug_trace && std::env::var_os(DEBUG_ENV).is_some_and(|v| !v.is_empty()) {
        eprintln!(
            "[pulp-rs] fallthrough → {} {}",
            cpp_path.display(),
            argv.join(" ")
        );
    }
    // Recursion guard propagates to the child so a misconfigured
    // install that symlinks `pulp-cpp` back to the Rust binary dies
    // fast with a clear error instead of spinning.
    // The marker goes to the child only. Setting it on this process would
    // be a process-wide side effect: every later delegation in the same
    // process (and every test sharing it) would silently report Disabled.
    let mut inv = Invocation::new(cpp_path.to_string_lossy().into_owned())
        .env(RECURSION_GUARD_ENV, "1");
    for a in argv {
        inv = inv.arg(a.clone());
    }
    spawner.run(&inv).map(Outcome::Delegated)
}

/// Helper for the "stubbed" branches in `cmd::*`: try to fall through
/// to `pulp-cpp`; if that's unavailable or opted-out, render the
/// provided pre-6e message on stderr and exit 2.
///
/// # Errors
///
/// Propagates spawner failure from [`delegate`].
pub fn delegate_or_stub(argv: &[String], stub_message: &str) -> Result<i32> {
    match delegate(argv)? {
        Outcome::Delegated(rc) => Ok(rc),
        Outcome::Disabled | Outcome::NotFound => {
            eprintln!("{stub_message}");
            Err(CliError::BadUsage("fallthrough unavailable".to_owned()))
        }
    }
}

/// Collect the Rust binary's own argv tail (everything after `argv[0]`)
/// so a stub site can pass the user's exact invocation to `pulp-cpp`
/// without threading the raw args through the entire command-dispatch
/// tree.
///
/// Stub callers should prefer this over calling `std::env::args()`
/// directly so the "skip argv[0]" convention stays consistent.
#[must_use]
pub fn current_argv_tail() -> Vec<String> {
    std::env::args().skip(1).collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proc::testing::RecordingSpawner;
    use std::cell::RefCell;

    struct FixedResolver(Option<PathBuf>);

    impl BinaryResolver for FixedResolver {
        fn resolve(&self, _name: &str) -> Option<PathBuf> {
            self.0.clone()
        }
    }

    /// Wrap an env mutation so parallel tests don't collide.
    struct EnvGuard {
        saved: Vec<(String, Option<std::ffi::OsString>)>,
        _lock: std::sync::MutexGuard<'static, ()>,
    }

    impl EnvGuard {
        fn pin(entries: &[(&str, Option<&str>)]) -> Self {
            let lock = crate::test_support::ENV_LOCK
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            let mut saved = Vec::new();
            for (k, v) in entries {
                saved.push(((*k).to_owned(), std::env::var_os(k)));
                match v {
                    Some(val) => std::env::set_var(k, val),
                    None => std::env::remove_var(k),
                }
            }
            Self { saved, _lock: lock }
        }
    }

    impl Drop for EnvGuard {
        fn drop(&mut self) {
            for (k, v) in self.saved.drain(..) {
                match v {
                    Some(val) => std::env::set_var(&k, val),
                    None => std::env::remove_var(&k),
                }
            }
        }
    }

    #[test]
    fn disabled_short_circuits_without_resolver_probe() {
        let _env = EnvGuard::pin(&[(DISABLE_ENV, Some("1")), (RECURSION_GUARD_ENV, None)]);
        let resolver = FixedResolver(None);
        let spawner = RecordingSpawner::ok();
        let out = delegate_with(&["doctor".to_owned()], &resolver, &spawner).unwrap();
        assert_eq!(out, Outcome::Disabled);
        assert!(spawner.calls.borrow().is_empty());
    }

    #[test]
    fn recursion_guard_blocks_fallthrough() {
        let _env = EnvGuard::pin(&[(DISABLE_ENV, None), (RECURSION_GUARD_ENV, Some("1"))]);
        let resolver = FixedResolver(Some(PathBuf::from("/usr/bin/pulp-cpp")));
        let spawner = RecordingSpawner::ok();
        let out = delegate_with(&["doctor".to_owned()], &resolver, &spawner).unwrap();
        assert_eq!(out, Outcome::Disabled);
    }

    #[test]
    fn missing_binary_yields_not_found_without_spawn() {
        let _env = EnvGuard::pin(&[(DISABLE_ENV, None), (RECURSION_GUARD_ENV, None)]);
        let resolver = FixedResolver(None);
        let spawner = RecordingSpawner::ok();
        let out = delegate_with(&["doctor".to_owned()], &resolver, &spawner).unwrap();
        assert_eq!(out, Outcome::NotFound);
        assert!(spawner.calls.borrow().is_empty());
    }

    #[test]
    fn delegates_with_resolved_binary_and_full_argv() {
        let _env = EnvGuard::pin(&[
            (DISABLE_ENV, None),
            (RECURSION_GUARD_ENV, None),
            ("PULP_RS_CPP_BINARY", None),
        ]);
        let resolver = FixedResolver(Some(PathBuf::from("/usr/local/bin/pulp-cpp")));
        let spawner = RecordingSpawner::with_codes(vec![0]);
        let argv = vec!["doctor".to_owned(), "--android".to_owned()];
        let out = delegate_with(&argv, &resolver, &spawner).unwrap();
        assert_eq!(out, Outcome::Delegated(0));
        let calls = spawner.calls.borrow();
        assert_eq!(calls.len(), 1);
        assert_eq!(calls[0].program, "/usr/local/bin/pulp-cpp");
        assert_eq!(calls[0].args, argv);
        // The recursion marker reaches the child, never this process.
        assert!(calls[0]
            .envs
            .iter()
            .any(|(k, v)| k == RECURSION_GUARD_ENV && v == "1"));
        assert!(std::env::var_os(RECURSION_GUARD_ENV).is_none());
    }

    #[test]
    fn propagates_child_exit_code() {
        let _env = EnvGuard::pin(&[
            (DISABLE_ENV, None),
            (RECURSION_GUARD_ENV, None),
            ("PULP_RS_CPP_BINARY", None),
        ]);
        let resolver = FixedResolver(Some(PathBuf::from("/usr/bin/pulp-cpp")));
        let spawner = RecordingSpawner::with_codes(vec![7]);
        let out = delegate_with(&["pr".to_owned()], &resolver, &spawner).unwrap();
        assert_eq!(out, Outcome::Delegated(7));
    }

    struct ProbeCapture<'a>(&'a RefCell<Option<String>>);

    impl BinaryResolver for ProbeCapture<'_> {
        fn resolve(&self, name: &str) -> Option<PathBuf> {
            *self.0.borrow_mut() = Some(name.to_owned());
            Some(PathBuf::from("/tmp/pulp-legacy"))
        }
    }

    #[test]
    fn custom_binary_env_takes_precedence() {
        let _env = EnvGuard::pin(&[
            (DISABLE_ENV, None),
            (RECURSION_GUARD_ENV, None),
            ("PULP_RS_CPP_BINARY", Some("pulp-legacy")),
        ]);
        let probed: RefCell<Option<String>> = RefCell::new(None);
        let resolver = ProbeCapture(&probed);
        let spawner = RecordingSpawner::with_codes(vec![0]);
        delegate_with(&["doctor".to_owned()], &resolver, &spawner).unwrap();
        assert_eq!(probed.borrow().as_deref(), Some("pulp-legacy"));
    }

    #[test]
    fn packaged_windows_sibling_candidates_include_exe_suffix() {
        let dir = Path::new("C:/pulp/bin");
        assert_eq!(
            executable_candidates(dir, "pulp-cpp", true),
            vec![dir.join("pulp-cpp"), dir.join("pulp-cpp.exe")]
        );
        assert_eq!(
            executable_candidates(dir, "pulp-cpp.exe", true),
            vec![dir.join("pulp-cpp.exe")]
        );
    }
}
