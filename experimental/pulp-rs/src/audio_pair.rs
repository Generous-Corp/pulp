//! Check the actual C++ audio delegate before trusting a measurement.
//! Project SDK pins describe what a project builds. They do not identify
//! the executable that will read a standalone WAV.

use command_group::CommandGroup;
use serde_json::json;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use crate::build_info::baked_cli_version;
use crate::fallthrough::{self, BinaryResolver, RECURSION_GUARD_ENV};

/// Only the version probe has a runtime and size limit. The engine may render
/// for as long as it needs. Once it exits, a descendant holding stdout must
/// neither block the launcher nor make a partial report look complete.
fn capture(cmd: &mut Command, probe: bool) -> Result<(i32, Vec<u8>), &'static str> {
    let unavailable = if probe {
        "version-unknown"
    } else {
        "companion-unavailable"
    };
    #[cfg(unix)]
    let signals = interrupt::Guard::install().map_err(|_| unavailable)?;
    let mut child = cmd
        .env(RECURSION_GUARD_ENV, "1")
        .stdout(Stdio::piped())
        .group_spawn()
        .map_err(|_| unavailable)?;
    let mut read = || {
        let start = Instant::now();
        let stdout = child.inner().stdout.take().ok_or(unavailable)?;
        let reader = std::thread::Builder::new()
            .spawn(move || {
                let mut buf = Vec::new();
                stdout
                    .take(if probe { 4097 } else { u64::MAX })
                    .read_to_end(&mut buf)?;
                Ok::<_, std::io::Error>(buf)
            })
            .map_err(|_| unavailable)?;
        let mut ended = None;
        loop {
            #[cfg(unix)]
            if signals.interrupt(&child) {
                return Err(unavailable);
            }
            if probe && start.elapsed() >= Duration::from_secs(10) {
                return Err("probe-timeout");
            }
            if let Some(status) = child.try_wait().map_err(|_| unavailable)? {
                if reader.is_finished() {
                    let data = reader
                        .join()
                        .map_err(|_| unavailable)?
                        .map_err(|_| unavailable)?;
                    let code = status.code().unwrap_or_else(|| {
                        #[cfg(unix)]
                        {
                            use std::os::unix::process::ExitStatusExt;
                            128 + status.signal().unwrap_or(1)
                        }
                        #[cfg(not(unix))]
                        {
                            1
                        }
                    });
                    return Ok((code, data));
                }
                if ended.get_or_insert_with(Instant::now).elapsed() >= Duration::from_secs(1) {
                    return Err(if probe {
                        "probe-timeout"
                    } else {
                        "companion-report-unavailable"
                    });
                }
            }
            std::thread::sleep(Duration::from_millis(10));
        }
    };
    read().map_err(|code| {
        let _ = child.kill();
        let _ = child.wait();
        code
    })
}

fn tool_version(program: &Path) -> Result<String, &'static str> {
    const UNKNOWN: &str = "version-unknown";
    let (code, bytes) = capture(
        Command::new(program)
            .arg("version")
            .env("PULP_UPDATE_CHECK_DISABLED", "1")
            .env_remove("PULP_USE_CPP")
            .env_remove("PULP_RS_CLI_VERSION")
            .stdin(Stdio::null())
            .stderr(Stdio::null()),
        true,
    )?;
    if code != 0 || bytes.len() > 4096 {
        return Err(UNKNOWN);
    }
    // Release archives and the MCP server use three canonical decimal components.
    let version = std::str::from_utf8(&bytes)
        .ok()
        .and_then(|s| s.lines().next())
        .and_then(|s| s.strip_prefix("Pulp SDK version: "))
        .ok_or(UNKNOWN)?;
    if version.split('.').count() != 3
        || !version
            .split('.')
            .all(|s| s.parse::<u32>().is_ok_and(|n| s == n.to_string()))
    {
        return Err(UNKNOWN);
    }
    Ok(version.to_owned())
}

/// A terminal sends Ctrl-C to the whole foreground group. An agent may signal
/// only its launcher. Relay that signal before reaping the exact child.
#[cfg(unix)]
mod interrupt {
    use command_group::{Signal, UnixChildExt};
    use std::sync::atomic::{AtomicI32, Ordering};

    static PENDING: AtomicI32 = AtomicI32::new(0);

    extern "C" fn note(sig: libc::c_int) {
        PENDING.store(sig, Ordering::Relaxed);
    }

    pub(super) struct Guard(Vec<(libc::c_int, libc::sigaction)>);

    impl Guard {
        pub(super) fn install() -> std::io::Result<Self> {
            let mut guard = Self(Vec::new());
            PENDING.store(0, Ordering::Relaxed);
            for sig in [libc::SIGINT, libc::SIGTERM] {
                // SAFETY: this single-command CLI owns the handlers only while
                // waiting. The handler uses one lock-free store. sigaction copies
                // the stack value, and each successful change is restored on drop.
                unsafe {
                    let mut old: libc::sigaction = std::mem::zeroed();
                    if libc::sigaction(sig, std::ptr::null(), &mut old) != 0 {
                        return Err(std::io::Error::last_os_error());
                    }
                    // A caller that ignores this signal, as nohup does, keeps it ignored.
                    if old.sa_sigaction == libc::SIG_IGN {
                        continue;
                    }
                    let mut action: libc::sigaction = std::mem::zeroed();
                    libc::sigemptyset(&mut action.sa_mask);
                    action.sa_sigaction = note as *const () as libc::sighandler_t;
                    action.sa_flags = libc::SA_RESTART;
                    if libc::sigaction(sig, &action, &mut old) != 0 {
                        return Err(std::io::Error::last_os_error());
                    }
                    guard.0.push((sig, old));
                }
            }
            Ok(guard)
        }

        pub(super) fn interrupt(&self, child: &command_group::GroupChild) -> bool {
            let Ok(sig) = Signal::try_from(PENDING.load(Ordering::Relaxed)) else {
                return false;
            };
            // Give the whole group a brief chance to finish its own cleanup.
            let _ = child.signal(sig);
            std::thread::sleep(std::time::Duration::from_millis(200));
            true
        }
    }

    impl Drop for Guard {
        fn drop(&mut self) {
            for (sig, old) in &self.0 {
                // SAFETY: old is the original action returned for this signal.
                unsafe { libc::sigaction(*sig, old, std::ptr::null_mut()) };
            }
            let pending = PENDING.swap(0, Ordering::Relaxed);
            if pending != 0 {
                // SAFETY: the original handlers are restored and the child
                // group has been cleaned up. Preserve normal shell status.
                unsafe { libc::raise(pending) };
            }
        }
    }
}

struct Pair {
    launcher: PathBuf,
    companion: PathBuf,
    version: Option<String>,
    problem: Option<&'static str>,
    selection: &'static str,
}

impl Pair {
    fn inspect(path: Option<&Path>, probe: bool) -> Self {
        let launcher = fallthrough::launcher_path().unwrap_or_else(|_| PathBuf::from("pulp"));
        let dir = launcher.parent().unwrap_or(Path::new("."));
        let companion = path.map_or_else(
            || {
                let mut name = dir.join(fallthrough::configured_cpp_binary());
                if cfg!(windows) && name.extension().is_none() {
                    name.set_extension("exe");
                }
                name
            },
            Path::to_owned,
        );
        let selection = if std::env::var_os("PULP_RS_CPP_BINARY").is_some_and(|v| !v.is_empty()) {
            "override"
        } else if companion
            .parent()
            .is_some_and(|p| p == dir.join("tools/cli"))
        {
            "checkout"
        } else {
            "automatic"
        };
        let result = path
            .filter(|_| probe)
            .ok_or("binary-missing")
            .and_then(tool_version);
        Self {
            launcher,
            companion,
            problem: result.as_ref().err().copied(),
            version: result.ok(),
            selection,
        }
    }

    fn identities(&self) -> String {
        format!(
            "{} ({}) selected {} ({}).",
            self.launcher.display(),
            baked_cli_version(),
            self.companion.display(),
            self.version.as_deref().unwrap_or("unknown")
        )
    }

    fn command(&self, args: &str) -> String {
        let path = self.launcher.to_string_lossy();
        let rollback = std::env::var_os("PULP_USE_CPP").is_some_and(|v| !v.is_empty());
        #[cfg(not(windows))]
        {
            let prefix = if rollback {
                "/usr/bin/env -u PULP_USE_CPP "
            } else {
                ""
            };
            format!("{prefix}'{}' {args}", path.replace('\'', "'\\''"))
        }
        #[cfg(windows)]
        {
            let run = format!("& '{}' {args}", path.replace('\'', "''"));
            if rollback {
                format!("& {{ $old = $env:PULP_USE_CPP; try {{ $env:PULP_USE_CPP = ''; {run} }} finally {{ $env:PULP_USE_CPP = $old }} }}")
            } else {
                run
            }
        }
    }

    fn reason(&self, code: &str) -> String {
        let detail = format!("{code}. {}", self.identities());
        if code == "probe-timeout" {
            return format!(
                "{detail} Version check exceeded 10 seconds. Retry when the host is less busy."
            );
        }
        if self.selection == "override" {
            return format!("{detail} Check or unset PULP_RS_CPP_BINARY and retry.");
        }
        let detail = if code == "binary-missing" {
            format!("{detail} Use PULP_RS_CPP_BINARY to name an engine outside the installation.")
        } else {
            detail
        };
        let dir = self.launcher.parent().unwrap_or(Path::new("."));
        if self.selection == "checkout"
            || dir.join("CMakeCache.txt").is_file()
            || dir.join("tools/cli").is_dir()
            || dir.parent().is_some_and(|root| {
                root.join("core").is_dir() && root.join("CMakeLists.txt").is_file()
            })
        {
            #[cfg(not(windows))]
            let build = format!("'{}'", dir.display().to_string().replace('\'', "'\\''"));
            #[cfg(windows)]
            let build = format!("'{}'", dir.display().to_string().replace('\'', "''"));
            return format!("{detail} Rebuild from the source root with tools/ci/governed-build.sh cmake --build {build} --target {}", fallthrough::CPP_BUILD_TARGET);
        }
        if code.starts_with("companion-") {
            return format!("{detail} Check the selected engine and its output.");
        }
        if std::env::var("PULP_UPDATE_CHECK_DISABLED").as_deref() == Ok("1") {
            return format!("{detail} Updates are disabled by PULP_UPDATE_CHECK_DISABLED=1. Restore the matching release from your package. Check with {}",self.command("doctor --versions --json"));
        }
        format!(
            "{detail} Repair with {}",
            self.command(&format!("upgrade --install --to {}", baked_cli_version()))
        )
    }

    fn refuse(&self, code: &str, json: bool) -> i32 {
        let reason = self.reason(code);
        if json {
            println!(
                "{}",
                json!({"schema_version":1, "exit_code":2,
                                    "available":false, "reason":reason})
            );
        } else {
            eprintln!("{reason}");
        }
        2
    }

    // Only an explicitly selected alternate engine takes this path. Preserve
    // its original numeric tokens instead of round-tripping the JSON numbers.
    fn disclosed_report(&self, args: &[String], validation: Option<&str>) -> i32 {
        let (rc, bytes) = match capture(Command::new(&self.companion).args(args), false) {
            Ok(result) => result,
            Err(code) => return self.refuse(code, true),
        };
        // A failed latency proof writes a separate report and exits 1 with
        // empty stdout. Preserve that failure and any signal exit unchanged.
        if (bytes.is_empty() && rc != 0 && validation.is_none()) || !(0..=2).contains(&rc) {
            return rc;
        }
        let report = std::str::from_utf8(&bytes).unwrap_or_default().trim();
        let Ok(serde_json::Value::Object(fields)) = serde_json::from_str(report) else {
            return self.refuse("companion-report-unavailable", true);
        };
        // A render or WAV summary has no validation verdict. A comparison
        // must say whether it passed. Doctor can carry separate per-value
        // checks without a top-level pass flag.
        let valid = if let Some(verb) = validation {
            let verdict = match fields.get("passed") {
                Some(value) => value.as_bool() == Some(rc == 0),
                None => verb != "compare" || rc == 2,
            };
            verdict
                && fields.get("exit_code").is_some_and(|v| *v == rc)
                && fields.get("available").and_then(serde_json::Value::as_bool) == Some(rc != 2)
                && fields
                    .get("reason")
                    .and_then(serde_json::Value::as_str)
                    .is_some_and(|s| rc != 2 || !s.is_empty())
        } else {
            !fields.get("exit_code").is_some_and(|v| *v != rc)
        };
        if !valid || fields.is_empty() || fields.contains_key("release_pair") {
            return self.refuse("companion-report-unavailable", true);
        }
        let info = json!({"launcher":self.launcher.to_string_lossy(), "launcher_version":baked_cli_version(),
                          "companion":self.companion.to_string_lossy(), "companion_version":self.version,
                          "selection":self.selection});
        println!("{{\"release_pair\":{info},{}", &report[1..]);
        rc
    }
}

/// An audio engine is the one beside the launcher, or one that the caller
/// names. A `pulp-cpp` that is only on `PATH` belongs to another installation.
fn selected(path: &Path) -> bool {
    std::env::var_os("PULP_RS_CPP_BINARY").is_some_and(|v| !v.is_empty())
        || fallthrough::launcher_path()
            .ok()
            .as_deref()
            .and_then(Path::parent)
            .is_some_and(|dir| {
                path.parent()
                    .is_some_and(|p| p == dir || p == dir.join("tools/cli"))
            })
}

pub(crate) fn warning() -> Option<String> {
    if fallthrough::is_fallthrough_disabled() || crate::build_info::baked_sdk_version().is_none() {
        return None;
    }
    let launcher = fallthrough::launcher_path().ok()?;
    let path = fallthrough::SystemResolver.resolve(&fallthrough::configured_cpp_binary());
    // Version queries must not execute an incidental program from PATH.
    let dir = launcher.parent()?;
    let adjacent = path
        .as_deref()
        .and_then(Path::parent)
        .is_some_and(|p| p == dir || p == dir.join("tools/cli"));
    let pair = Pair::inspect(path.as_deref(), adjacent);
    if path.is_none() {
        return Some(pair.reason("binary-missing"));
    }
    if !adjacent {
        return Some(format!(
            "Audio engine outside the installation. {} A measurement uses an engine outside the installation only when PULP_RS_CPP_BINARY names it.",
            pair.identities()
        ));
    }
    match pair.version.as_deref() {
        Some(v) if v == baked_cli_version() => None,
        Some(_) => Some(pair.reason("version-mismatch")),
        None => Some(pair.reason(pair.problem.unwrap_or("version-unknown"))),
    }
}

pub(crate) fn check(args: &[String], path: Option<&Path>) -> Option<i32> {
    // Classify without global flags, but pass the original argv to the engine.
    let mut words = args
        .iter()
        .map(String::as_str)
        .filter(|s| *s != "--no-color");
    if words.next()? != "audio" {
        return None;
    }
    let words: Vec<_> = words.collect();
    let path = path.filter(|p| selected(p));
    let measure = match words.as_slice() {
        ["validate", "list", "--help" | "-h"] => {
            println!("Usage: pulp audio validate list [--json]");
            return Some(0);
        }
        ["validate", "list", options @ ..] => {
            return Some(crate::audio_catalog::list(options, path.is_some()))
        }
        ["validate", _, "--help" | "-h"]
        | []
        | ["validate" | "render" | "help" | "-h" | "--help"]
        | ["validate" | "render", "--help" | "-h" | "help"] => false,
        ["validate" | "render", ..] => true,
        _ => return None,
    };
    let pair = Pair::inspect(path, true);
    let json = words.contains(&"--json");
    let code = match pair.version.as_deref() {
        _ if path.is_none() => "binary-missing",
        None => pair.problem.unwrap_or("version-unknown"),
        Some(v) if v == baked_cli_version() && pair.selection != "override" => return None,
        Some(_) if measure && pair.selection != "automatic" => {
            eprintln!("Audio {}. {}", pair.selection, pair.identities());
            let validation = match words.as_slice() {
                ["validate", verb @ ("compare" | "doctor"), ..] => Some(*verb),
                _ => None,
            };
            return json.then(|| pair.disclosed_report(args, validation));
        }
        Some(v) if v == baked_cli_version() => return None,
        Some(_) => "version-mismatch",
    };
    if !measure {
        eprintln!("{}", pair.reason(code));
        if pair.version.is_none() {
            // Never retry a hung or unreadable executable just to show help.
            println!("Offline audio commands: pulp audio render and pulp audio validate.\nFor installation details run pulp doctor --versions --json.");
            return Some(0);
        }
        return None;
    }
    Some(pair.refuse(code, json))
}
