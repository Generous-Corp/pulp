//! `pulp-rs upgrade [--check-only] [--notes] [--json] [--install]` orchestrator.
//!
//! # Scope
//!
//! The launcher checks for a release by default. Only `--install`
//! replaces tools. It checks the incoming release before any swap.
//! A test-only dry run writes a marker in place of installing.
//!
//! # Flag surface
//!
//! ```text
//! --check-only   Use the cache when fresh, otherwise check for an update.
//! --notes        Report the requested version hop with empty entries.
//! --json         Emit structured output on a per-flag basis.
//! --install      Download and install the selected release.
//! ```
//!
//! Environment overrides:
//!
//! | Var                             | Effect                              |
//! |---------------------------------|-------------------------------------|
//! | `PULP_UPDATE_CHECK_DISABLED=1`  | Short-circuits every fetch path.    |
//! | `PULP_RS_CLI_VERSION=X.Y.Z`     | Overrides the installed-version probe. |
//! | `PULP_RS_UPGRADE_REPO=owner/r`  | Overrides the GitHub repo URL.       |
//! | `PULP_HOME=/tmp/.../`           | Overrides the cache / marker dir.    |
//!
//! # JSON shapes
//!
//! `--check-only --json`:
//!
//! ```json
//! {
//!   "installed": "0.37.0",
//!   "latest":    "0.40.0",
//!   "is_newer":  true,
//!   "release_notes_url": "https://github.com/...",
//!   "source": "cache"
//! }
//! ```
//!
//! `--notes --json` (use the target `pulp-cpp` for migration entries):
//!
//! ```json
//! {
//!   "from": "0.37.0",
//!   "to":   "0.40.0",
//!   "entries": []
//! }
//! ```

mod release_set;

use std::io::Write;

use serde_json::{json, Value};

use crate::error::{CliError, Result};
use crate::parse::SemverCompat;
use crate::update::{self, is_cache_stale, now_epoch_sec, Fetcher};
use std::cmp::Ordering;

/// Default GitHub owner/repo for the release feed. Matches the
/// `PULP_GITHUB_REPO` macro in the C++ CLI.
pub const DEFAULT_REPO: &str = "Generous-Corp/pulp";

/// Flags parsed out of `pulp-rs upgrade …`.
///
/// `struct_excessive_bools` fires here because we have four booleans
/// in a row. A state machine would be the "right" refactor, but
/// every flag genuinely is independent — clap parses them as flat
/// booleans and the run dispatcher already maps the combinations to
/// an action. Suppress per-site rather than forcing a clap shape the
/// C++ surface doesn't have.
#[allow(clippy::struct_excessive_bools)]
#[derive(Debug, Default, Clone)]
pub struct UpgradeArgs {
    /// `--check-only` uses fresh cached release information when available.
    pub check_only: bool,
    /// `--notes` reports the version hop without installing.
    pub notes: bool,
    /// `--json` — emit structured output where applicable.
    pub json: bool,
    /// `--install` — download and install the selected release.
    pub install: bool,
    /// `--from X` — override installed-version probe.
    pub from_override: Option<String>,
    /// `--to Y` — override cached-latest probe.
    pub to_override: Option<String>,
    /// Internal dispatch flag: bypass the 24h TTL and synchronously
    /// ask GitHub. Used for user-invoked `pulp upgrade` / `--install`
    /// so a just-published release is visible immediately.
    pub force_refresh: bool,
}

/// Parse the post-`upgrade` argument slice into [`UpgradeArgs`].
/// Unknown flags are ignored (mirrors the permissive C++ parser).
#[must_use]
pub fn parse_args(args: &[String]) -> UpgradeArgs {
    let mut out = UpgradeArgs::default();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--check-only" => out.check_only = true,
            "--notes" => out.notes = true,
            "--json" => out.json = true,
            "--install" => out.install = true,
            "--from" if i + 1 < args.len() => {
                out.from_override = Some(args[i + 1].clone());
                i += 1;
            }
            "--to" if i + 1 < args.len() => {
                out.to_override = Some(args[i + 1].clone());
                i += 1;
            }
            _ => {} // ignore unknowns so we can be permissive like C++
        }
        i += 1;
    }
    out
}

/// Run with a live [`update::UreqFetcher`] as the upstream. Tests
/// never hit this — they call [`run_with`] with a fake fetcher.
///
/// # Errors
///
/// [`CliError::Io`] for cache read/write failures.
/// [`CliError::Other`] for a failed fetch when the cache was empty.
pub fn run(args: &UpgradeArgs, out: &mut impl Write) -> Result<()> {
    let fetcher = update::UreqFetcher;
    run_with(args, &fetcher, out)
}

/// Generic form that accepts any [`Fetcher`]. This is the testable
/// entry point.
///
/// # Errors
///
/// See [`run`].
pub fn run_with<F: Fetcher>(args: &UpgradeArgs, fetcher: &F, out: &mut impl Write) -> Result<()> {
    // Global kill-switch used by CI and the update-mode=off path.
    // Covers every branch below, so set it once and we can't
    // accidentally pass-through on a mis-refactored code path.
    if std::env::var("PULP_UPDATE_CHECK_DISABLED").ok().as_deref() == Some("1") {
        return do_disabled(args, out);
    }

    if args.notes {
        return do_notes(args, out);
    }
    if args.check_only {
        return do_check_only(args, fetcher, out).map(drop);
    }
    if args.install {
        return do_install(args, fetcher, out);
    }
    // Default path: same as --check-only from the user's POV.
    do_check_only(args, fetcher, out).map(drop)
}

fn do_disabled(args: &UpgradeArgs, out: &mut impl Write) -> Result<()> {
    let installed = effective_installed(args);
    if args.json {
        let obj = json!({
            "installed": installed,
            "latest": "",
            "is_newer": false,
            "release_notes_url": "",
            "source": "disabled",
        });
        let s = serde_json::to_string_pretty(&obj).unwrap_or_else(|_| "{}".to_owned());
        writeln!(out, "{s}").map_err(|e| CliError::io("<stdout>", e))?;
    } else {
        writeln!(
            out,
            "pulp-rs upgrade: update checks are disabled via PULP_UPDATE_CHECK_DISABLED=1"
        )
        .map_err(|e| CliError::io("<stdout>", e))?;
    }
    Ok(())
}

fn do_notes(args: &UpgradeArgs, out: &mut impl Write) -> Result<()> {
    let from = update::release_version(&installed_identity(args))?.to_string();
    let to = update::release_version(args.to_override.as_deref().unwrap_or(&from))?.to_string();
    if args.json {
        let obj = json!({
            "from": from,
            "to": to,
            "entries": Value::Array(vec![]),
        });
        let s = serde_json::to_string_pretty(&obj).unwrap_or_else(|_| "{}".to_owned());
        writeln!(out, "{s}").map_err(|e| CliError::io("<stdout>", e))?;
    } else {
        writeln!(out, "Migration notes for v{from} -> v{to}")
            .map_err(|e| CliError::io("<stdout>", e))?;
        writeln!(
            out,
            "  (Migration index not yet ported to pulp-rs; no notes available.)"
        )
        .map_err(|e| CliError::io("<stdout>", e))?;
    }
    Ok(())
}

fn do_check_only<F: Fetcher>(
    args: &UpgradeArgs,
    fetcher: &F,
    out: &mut impl Write,
) -> Result<String> {
    discover(args, fetcher, out, None).map(|entry| entry.latest_version)
}

fn check_implicit_target(running: &str, target: &str) -> Result<()> {
    let candidate = update::release_version(target)?;
    let current = update::release_version(running).map_err(|_| CliError::Other(format!(
        "unknown running launcher version {running:?}. Choose an explicit release with `pulp upgrade --install --to {target}`."
    )))?;
    if current.pre.as_str() != "dev" && candidate.cmp_precedence(&current).is_lt() {
        return Err(CliError::Other(format!(
            "release {target} is older than the running launcher {running}. To choose that older release, run `pulp upgrade --install --to {target}`."
        )));
    }
    Ok(())
}

fn discover<F: Fetcher>(
    args: &UpgradeArgs,
    fetcher: &F,
    out: &mut impl Write,
    install_version: Option<&str>,
) -> Result<update::CacheEntry> {
    let identity = installed_identity(args);
    if args.from_override.as_ref() == Some(&identity) {
        update::release_version(&identity)?;
    }
    let current = update::release_version(&identity).ok();
    let installed = current.as_ref().map_or(identity, ToString::to_string);
    let owner_repo =
        std::env::var("PULP_RS_UPGRADE_REPO").unwrap_or_else(|_| DEFAULT_REPO.to_owned());

    let cache_path_opt = update::cache_path();
    let previous = cache_path_opt
        .as_deref()
        .map(update::read_cache)
        .transpose()?
        .unwrap_or_default()
        .unwrap_or_default();

    // Decide whether to hit the fetcher at all. User-invoked upgrade
    // checks force a refresh so releases published inside the 24h TTL
    // are discoverable immediately. Also refresh impossible cache
    // states, e.g. "latest" older than the running binary.
    let now = now_epoch_sec();
    let has_target_override = args.to_override.is_some();
    let cache_behind_installed = current.as_ref().is_some_and(|current| {
        update::release_version(&previous.latest_version)
            .is_ok_and(|cached| cached.cmp_precedence(current).is_lt())
    });
    let should_refresh = !has_target_override
        && (args.force_refresh
            || previous.latest_version.is_empty()
            || is_cache_stale(&previous, now, 24)
            || cache_behind_installed);

    let (cache_entry, source) = if should_refresh {
        let mut next = previous.clone();
        next.schema = update::CACHE_SCHEMA_VERSION;
        next.last_check_epoch_sec = now;
        match fetcher.fetch_latest_release(&owner_repo) {
            Ok(r) => {
                next.latest_version = update::release_version(&r.latest_version)?.to_string();
                next.release_notes_url = r.release_notes_url;
                (next, "fetch")
            }
            Err(e) => {
                // On explicit refresh paths, do not silently report an
                // old cached release as "latest"; that was the v0.78.3
                // verification failure. If this was only a TTL refresh
                // and we have a prior value, keep the old resilience.
                if args.force_refresh
                    || cache_behind_installed
                    || previous.latest_version.is_empty()
                {
                    return Err(CliError::Other(format!(
                        "could not refresh latest version: {e}"
                    )));
                }
                (next, "cache")
            }
        }
    } else {
        (previous, "cache")
    };

    // Override via --to if the caller wants a specific target.
    let latest = args
        .to_override
        .clone()
        .unwrap_or_else(|| cache_entry.latest_version.clone());

    let candidate = update::release_version(&latest)?;
    let latest = candidate.to_string();
    if let Some(running) = install_version.filter(|_| !has_target_override) {
        check_implicit_target(running, &latest)?;
    }
    // Failed TTL refreshes retain the check-only backoff. Installs publish
    // their cache only after the replacement succeeds.
    if should_refresh && install_version.is_none() {
        if let Some(ref path) = cache_path_opt {
            let _ = update::write_cache(path, &cache_entry);
        }
    }

    let order = current.map(|current| current.cmp_precedence(&candidate));
    let selected = update::CacheEntry {
        latest_version: latest.clone(),
        release_notes_url: release_notes_url_for(&owner_repo, &latest, &cache_entry),
        ..cache_entry
    };

    if args.json {
        let obj = json!({
            "installed": installed,
            "latest":    latest,
            "is_newer":  order == Some(Ordering::Less),
            "release_notes_url": selected.release_notes_url,
            "source":    source,
        });
        let s = serde_json::to_string_pretty(&obj).unwrap_or_else(|_| "{}".to_owned());
        writeln!(out, "{s}").map_err(|e| CliError::io("<stdout>", e))?;
        return Ok(selected);
    }

    writeln!(out, "Installed: v{installed}").map_err(|e| CliError::io("<stdout>", e))?;
    writeln!(out, "Latest:    v{latest}").map_err(|e| CliError::io("<stdout>", e))?;
    if !selected.release_notes_url.is_empty() {
        writeln!(out, "Notes:     {}", selected.release_notes_url).map_err(|e| CliError::io("<stdout>", e))?;
    }
    if !args.install {
        let message = match order {
            Some(Ordering::Less) => "A newer release is available.",
            Some(Ordering::Equal) => "You're on the latest release.",
            Some(Ordering::Greater) => "You're ahead of the latest release.",
            None => "Cannot compare release versions.",
        };
        writeln!(out, "{message}").map_err(|e| CliError::io("<stdout>", e))?;
    }
    Ok(selected)
}

/// Install the launcher, native engine and MCP server as one release.
///
/// The C++ self-replace flow swaps the running binary with the file
/// named `pulp` from the release tarball. In the dual-binary layout
/// that file is the Rust binary, so delegating would clobber
/// `pulp-cpp` and break the fallthrough chain. Rust owns the install:
/// check the archive and the tools it contains before the first swap.
/// Historical single-binary releases keep their original layout.
///
/// Test / sandbox short-circuits:
///
/// - `PULP_UPGRADE_INSTALL_DRY_RUN=1` skips the network + replace
///   work and writes the legacy `pending-upgrade` marker. Tests and
///   the sandbox-e2e harness use this so the install surface is
///   exercised without HTTP traffic.
/// - `PULP_UPGRADE_INSTALL_TARBALL_DIR=/some/dir` (test-only) treats
///   that directory as the already-extracted archive — no download,
///   no extraction. Combined with a custom `--from` / `--to`, this
///   lets the integration test plant fake binaries and assert they
///   land at the planned destinations.
fn do_install<F: Fetcher>(args: &UpgradeArgs, fetcher: &F, out: &mut impl Write) -> Result<()> {
    let dry_run = std::env::var("PULP_UPGRADE_INSTALL_DRY_RUN")
        .ok()
        .as_deref()
        == Some("1");
    // Resolve once, before discovery. A launcher symlink may be retargeted
    // while we wait for a response. Keep writing to the guarded installation.
    let launcher = if dry_run {
        None
    } else {
        let path = crate::install::InstallPlan::resolve_launcher()?;
        crate::install::check_launcher_path(&path)?;
        Some(path)
    };

    install_at(args, fetcher, out, launcher)
}

fn install_at<F: Fetcher>(
    args: &UpgradeArgs,
    fetcher: &F,
    out: &mut impl Write,
    launcher: Option<std::path::PathBuf>,
) -> Result<()> {
    // The launcher is this running program. An implicit target was compared
    // with its version, so those bytes must still be in place at replacement.
    let original = launcher.as_deref().map(release_set::launcher_bytes).transpose()?;
    // Resolve target version via the discovery path. For real installs,
    // if the user did not provide an explicit `--to`, bypass the 24h TTL
    // so a freshly published release is visible immediately. Keep dry-run
    // installs hermetic for tests and sandbox probes.
    let mut discovery_args = args.clone();
    discovery_args.force_refresh =
        launcher.is_some() && args.to_override.as_deref().map_or(true, str::is_empty);
    // Install the exact release we just reported. A best-effort cache
    // write can fail or another process can refresh it between calls.
    let running = crate::build_info::baked_cli_version();
    let selected = discover(&discovery_args, fetcher, out, Some(running))?;
    let target = selected.latest_version.clone();

    let Some(launcher) = launcher else {
        return write_pending_marker(args, out);
    };
    let plan = crate::install::InstallPlan::for_launcher(&target, launcher);

    // Test seam: when set, treat the directory as a pre-extracted
    // archive. Skips download + tar — used by the sandbox-e2e dual-
    // binary swap test so we can validate the replacement logic
    // without a real GitHub round-trip.
    let tarball_dir_override = std::env::var("PULP_UPGRADE_INSTALL_TARBALL_DIR").ok();
    let downloaded;
    let archive = if let Some(dir) = tarball_dir_override.as_deref() {
        crate::install::locate_binaries_in_archive(std::path::Path::new(dir))?
    } else {
        downloaded = release_set::Scratch::new()?;
        crate::install::fetch_and_extract(&plan, downloaded.path())?
    };

    release_set::check(&archive, &plan.version)?;
    let broker_config = verified_broker_config(&plan, &archive)?;

    let (report, broker_install) = crate::install::install_with_broker(&plan, &archive, || {
        if args.to_override.is_none() && Some(release_set::launcher_bytes(&plan.self_path)?) != original {
            return Err(CliError::Other("Another program changed Pulp during this upgrade. Run it again.".to_owned()));
        }
        Ok(())
    }, || {
        let Some(broker_config) = broker_config else {
            return crate::install::ControlBrokerInstall::NotPresent;
        };
        optional_broker_outcome(
            crate::install::install_control_broker_with(&plan, &archive, |_, rollback_binary| {
                crate::control_broker_service::reconcile_control_broker_service_transactional(
                    &broker_config,
                    rollback_binary,
                )
                .map(|_| ())
                .map_err(|error| {
                    CliError::Other(format!(
                        "control broker activation failed [{}]: {error}",
                        error.code()
                    ))
                })
            }),
            &mut std::io::stderr(),
        )
    })?;
    persist_successful_install_cache(&target, args.to_override.is_none().then_some(selected));

    if !args.json {
        writeln!(out, "  \u{2713} Pulp CLI upgraded to v{target}")
            .map_err(|e| CliError::io("<stdout>", e))?;
        if report.cpp_replaced {
            writeln!(out, "    (pulp-cpp replaced)").map_err(|e| CliError::io("<stdout>", e))?;
        } else if report.cpp_created {
            writeln!(out, "    (pulp-cpp installed alongside)")
                .map_err(|e| CliError::io("<stdout>", e))?;
        }
        if report.mcp_replaced {
            writeln!(out, "    (pulp-mcp replaced)").map_err(|e| CliError::io("<stdout>", e))?;
        } else if report.mcp_created {
            writeln!(out, "    (pulp-mcp installed alongside)")
                .map_err(|e| CliError::io("<stdout>", e))?;
        }
        match broker_install {
            crate::install::ControlBrokerInstall::Replaced => {
                writeln!(
                    out,
                    "    (health-only control broker replaced and reachable-unverified)"
                )
                .map_err(|e| CliError::io("<stdout>", e))?;
            }
            crate::install::ControlBrokerInstall::Created => {
                writeln!(
                    out,
                    "    (health-only control broker installed and reachable-unverified)"
                )
                .map_err(|e| CliError::io("<stdout>", e))?;
            }
            crate::install::ControlBrokerInstall::NotPresent => {}
        }
    }
    Ok(())
}

/// The broker is optional: by the time it is reconciled the CLI, its sibling
/// binaries and their shared runtime are already installed, so a broker that
/// cannot activate is reported as a warning, exactly as `install.sh` does,
/// and the upgrade still succeeds.
fn optional_broker_outcome(
    result: Result<crate::install::ControlBrokerInstall>,
    err: &mut impl Write,
) -> crate::install::ControlBrokerInstall {
    match result {
        Ok(outcome) => outcome,
        Err(error) => {
            let _ = writeln!(
                err,
                "warning: Pulp CLI upgraded, but {error}. The optional health-only broker is not \
                 running; the CLI works without it. Run `pulp doctor --only 'Control broker'` \
                 after correcting the reported error."
            );
            crate::install::ControlBrokerInstall::NotPresent
        }
    }
}

fn verified_broker_config(
    plan: &crate::install::InstallPlan,
    archive: &crate::install::ExtractedArchive,
) -> Result<Option<crate::control_broker_service::ControlBrokerServiceConfig>> {
    let Some(broker) = archive.new_control_broker.as_deref() else {
        return Ok(None);
    };
    let config = crate::install::control_broker_service_config_for_plan(plan, false)?;
    crate::control_broker_service::verify_control_broker_payload(broker, config.command_timeout)
        .map_err(|error| {
            CliError::Other(format!(
                "control broker payload verification failed [{}]: {error}",
                error.code()
            ))
        })?;
    Ok(Some(config))
}

fn release_notes_url_for(owner_repo: &str, version: &str, cache: &update::CacheEntry) -> String {
    if !version.is_empty() && cache.latest_version == version && !cache.release_notes_url.is_empty()
    {
        return cache.release_notes_url.clone();
    }
    if version.is_empty() {
        String::new()
    } else {
        format!("https://github.com/{owner_repo}/releases/tag/v{version}")
    }
}

/// A fetched release replaces the cached one. An explicit version does not
/// hide a newer release that was already discovered.
fn persist_successful_install_cache(version: &str, fetched: Option<update::CacheEntry>) {
    let Some(path) = update::cache_path() else {
        return;
    };
    let owner_repo =
        std::env::var("PULP_RS_UPGRADE_REPO").unwrap_or_else(|_| DEFAULT_REPO.to_owned());
    let previous = fetched
        .or_else(|| update::read_cache(&path).ok().flatten())
        .unwrap_or_default();
    let installed_is_latest = update::release_version(&previous.latest_version)
        .ok()
        .zip(update::release_version(version).ok())
        .map_or(true, |(cached, installed)| {
            cached.pre.as_str() == "dev" || cached.cmp_precedence(&installed).is_le()
        });
    let mut entry = previous.clone();
    entry.schema = update::CACHE_SCHEMA_VERSION;
    entry.last_check_epoch_sec = now_epoch_sec();
    if installed_is_latest {
        entry.latest_version = version.to_owned();
        entry.release_notes_url = release_notes_url_for(&owner_repo, version, &previous);
        entry.banner_shown_for_version = version.to_owned();
    }
    let _ = update::write_cache(&path, &entry);
}

fn write_pending_marker(args: &UpgradeArgs, out: &mut impl Write) -> Result<()> {
    let Some(home) = crate::config::pulp_home() else {
        return Ok(());
    };
    let marker = home.join("pending-upgrade");
    std::fs::create_dir_all(&home).map_err(|e| CliError::io(home.clone(), e))?;
    std::fs::write(&marker, effective_installed(args))
        .map_err(|e| CliError::io(marker.clone(), e))?;
    if !args.json {
        writeln!(
            out,
            "    (install stubbed; marker written to {})",
            marker.display()
        )
        .map_err(|e| CliError::io("<stdout>", e))?;
    }
    Ok(())
}

/// Installed-version probe with `--from` override and the shared
/// CLI-version fallback.
fn effective_installed(args: &UpgradeArgs) -> String {
    SemverCompat::parse(&installed_identity(args)).bare().to_owned()
}

fn installed_identity(args: &UpgradeArgs) -> String {
    args.from_override
        .clone()
        .filter(|version| !version.is_empty())
        .unwrap_or_else(crate::build_info::cli_version_string)
}

/// Normalize an incoming version string so a leading `v` doesn't
/// fool the comparison. Public for the CLI binary's use only;
/// internal code already routes through [`SemverCompat`].
#[must_use]
#[allow(dead_code)] // surface-reserving export for external callers
pub fn normalize(v: &str) -> String {
    SemverCompat::parse(v).raw
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::test_support::ENV_LOCK;
    use std::cell::Cell;

    struct OkFetcher {
        calls: Cell<u32>,
        latest: String,
        url: String,
    }

    impl OkFetcher {
        fn new(latest: &str, url: &str) -> Self {
            Self {
                calls: Cell::new(0),
                latest: latest.to_owned(),
                url: url.to_owned(),
            }
        }
    }

    impl Fetcher for OkFetcher {
        fn fetch_latest_release(&self, _repo: &str) -> Result<update::FetchResult> {
            self.calls.set(self.calls.get() + 1);
            Ok(update::FetchResult {
                latest_version: self.latest.clone(),
                release_notes_url: self.url.clone(),
            })
        }
    }

    struct ErrFetcher;

    impl Fetcher for ErrFetcher {
        fn fetch_latest_release(&self, _repo: &str) -> Result<update::FetchResult> {
            Err(CliError::Other("boom".to_owned()))
        }
    }

    /// Build an isolated env and return the temp dir + a guard that
    /// holds the mutex. Drop the guard to release the env for the
    /// next test.
    fn isolated_env() -> (tempfile::TempDir, std::sync::MutexGuard<'static, ()>) {
        // If a previous test panicked while holding the lock, the
        // mutex is poisoned — `into_inner` lets us recover. The
        // panic itself will still be visible in test output.
        let guard = ENV_LOCK
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let td = tempfile::tempdir().unwrap();
        std::env::set_var("PULP_HOME", td.path());
        std::env::remove_var("PULP_UPDATE_CHECK_DISABLED");
        std::env::remove_var("PULP_RS_UPGRADE_REPO");
        std::env::set_var("PULP_RS_CLI_VERSION", "0.37.0");
        // Critical safety net: default every test to the dry-run
        // install path so a stray `args.install = true` never
        // downloads a release tarball and overwrites the test
        // binary. Tests that exercise the real install path (the
        // tarball-dir seam) clear this themselves.
        std::env::set_var("PULP_UPGRADE_INSTALL_DRY_RUN", "1");
        (td, guard)
    }

    #[test]
    fn parse_args_parses_every_flag() {
        let a = parse_args(&[
            "--check-only".to_owned(),
            "--notes".to_owned(),
            "--json".to_owned(),
            "--install".to_owned(),
            "--from".to_owned(),
            "0.30.0".to_owned(),
            "--to".to_owned(),
            "0.40.0".to_owned(),
        ]);
        assert!(a.check_only && a.notes && a.json && a.install);
        assert_eq!(a.from_override.as_deref(), Some("0.30.0"));
        assert_eq!(a.to_override.as_deref(), Some("0.40.0"));
    }

    #[test]
    fn disabled_env_short_circuits_fetch() {
        let (_td, _g) = isolated_env();
        std::env::set_var("PULP_UPDATE_CHECK_DISABLED", "1");
        let fake = OkFetcher::new("0.99.0", "https://x");
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["source"], "disabled");
        assert_eq!(v["is_newer"], false);
        assert_eq!(fake.calls.get(), 0);
        std::env::remove_var("PULP_UPDATE_CHECK_DISABLED");
    }

    #[test]
    fn check_only_hits_fetcher_when_cache_empty() {
        let (_td, _g) = isolated_env();
        let fake = OkFetcher::new("0.40.0", "https://github.com/x/y/releases/tag/v0.40.0");
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["installed"], "0.37.0");
        assert_eq!(v["latest"], "0.40.0");
        assert_eq!(v["is_newer"], true);
        assert_eq!(v["source"], "fetch");
        assert_eq!(fake.calls.get(), 1);
    }

    #[test]
    fn check_only_skips_fetcher_when_cache_fresh() {
        let (_td, _g) = isolated_env();
        // Prime the cache so the next call doesn't need the fetcher.
        let now = now_epoch_sec();
        let cache = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: now,
            latest_version: "0.40.0".to_owned(),
            release_notes_url: "https://x".to_owned(),
            banner_shown_for_version: String::new(),
        };
        update::write_cache(&update::cache_path().unwrap(), &cache).unwrap();

        let fake = OkFetcher::new("0.99.0", "https://unused");
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["latest"], "0.40.0");
        assert_eq!(v["source"], "cache");
        assert_eq!(fake.calls.get(), 0);
    }

    #[test]
    fn check_only_force_refresh_hits_fetcher_even_when_cache_fresh() {
        let (_td, _g) = isolated_env();
        std::env::set_var("PULP_RS_CLI_VERSION", "0.78.2");
        let now = now_epoch_sec();
        let cache = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: now,
            latest_version: "0.78.2".to_owned(),
            release_notes_url: "https://github.com/danielraffel/pulp/releases/tag/v0.78.2"
                .to_owned(),
            banner_shown_for_version: "0.78.2".to_owned(),
        };
        update::write_cache(&update::cache_path().unwrap(), &cache).unwrap();

        let fake = OkFetcher::new(
            "0.78.3",
            "https://github.com/danielraffel/pulp/releases/tag/v0.78.3",
        );
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            force_refresh: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["installed"], "0.78.2");
        assert_eq!(v["latest"], "0.78.3");
        assert_eq!(
            v["release_notes_url"],
            "https://github.com/danielraffel/pulp/releases/tag/v0.78.3"
        );
        assert_eq!(v["source"], "fetch");
        assert_eq!(fake.calls.get(), 1);
        let refreshed = update::read_cache(&update::cache_path().unwrap())
            .unwrap()
            .unwrap();
        assert_eq!(refreshed.latest_version, "0.78.3");
    }

    #[test]
    fn check_only_refreshes_cache_that_is_older_than_installed() {
        let (_td, _g) = isolated_env();
        std::env::set_var("PULP_RS_CLI_VERSION", "0.78.3");
        let cache = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: now_epoch_sec(),
            latest_version: "0.78.2".to_owned(),
            release_notes_url: "https://github.com/danielraffel/pulp/releases/tag/v0.78.2"
                .to_owned(),
            banner_shown_for_version: "0.78.2".to_owned(),
        };
        update::write_cache(&update::cache_path().unwrap(), &cache).unwrap();

        let fake = OkFetcher::new(
            "0.78.3",
            "https://github.com/danielraffel/pulp/releases/tag/v0.78.3",
        );
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["latest"], "0.78.3");
        assert_eq!(v["source"], "fetch");
        assert_eq!(fake.calls.get(), 1);
    }

    #[test]
    fn check_only_stale_cache_fetch_failure_advances_backoff() {
        let (_td, _g) = isolated_env();
        std::env::set_var("PULP_RS_CLI_VERSION", "0.78.2");
        let cache = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: 1,
            latest_version: "0.78.3".to_owned(),
            release_notes_url: "https://github.com/danielraffel/pulp/releases/tag/v0.78.3"
                .to_owned(),
            banner_shown_for_version: String::new(),
        };
        update::write_cache(&update::cache_path().unwrap(), &cache).unwrap();

        let args = UpgradeArgs {
            check_only: true,
            json: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &ErrFetcher, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["latest"], "0.78.3");
        assert_eq!(v["source"], "cache");

        let refreshed = update::read_cache(&update::cache_path().unwrap())
            .unwrap()
            .unwrap();
        assert_eq!(refreshed.latest_version, "0.78.3");
        assert!(
            refreshed.last_check_epoch_sec > 1,
            "failed TTL refresh should still back off"
        );
    }

    #[test]
    fn check_only_to_override_reports_matching_notes_url_without_fetch() {
        let (_td, _g) = isolated_env();
        let cache = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: now_epoch_sec(),
            latest_version: "0.78.2".to_owned(),
            release_notes_url: "https://github.com/danielraffel/pulp/releases/tag/v0.78.2"
                .to_owned(),
            banner_shown_for_version: "0.78.2".to_owned(),
        };
        update::write_cache(&update::cache_path().unwrap(), &cache).unwrap();

        let fake = OkFetcher::new("0.99.0", "https://unused");
        let args = UpgradeArgs {
            check_only: true,
            json: true,
            to_override: Some("0.78.3".to_owned()),
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["latest"], "0.78.3");
        assert_eq!(
            v["release_notes_url"],
            format!("https://github.com/{DEFAULT_REPO}/releases/tag/v0.78.3")
        );
        assert_eq!(v["source"], "cache");
        assert_eq!(fake.calls.get(), 0);
    }

    #[test]
    fn check_only_surfaces_error_when_cache_empty_and_fetch_fails() {
        let (_td, _g) = isolated_env();
        let args = UpgradeArgs {
            check_only: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        let err = run_with(&args, &ErrFetcher, &mut buf).unwrap_err();
        assert!(err.to_string().contains("could not refresh latest"));
    }

    #[test]
    fn notes_lane_json_shape_is_stable() {
        let (_td, _g) = isolated_env();
        let args = UpgradeArgs {
            notes: true,
            json: true,
            from_override: Some("0.30.0".to_owned()),
            to_override: Some("0.40.0".to_owned()),
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &ErrFetcher, &mut buf).unwrap();
        let v: Value = serde_json::from_slice(&buf).unwrap();
        assert_eq!(v["from"], "0.30.0");
        assert_eq!(v["to"], "0.40.0");
        assert!(v["entries"].as_array().unwrap().is_empty());
    }

    #[test]
    fn prefixed_from_and_to_show_one_prefix() {
        let (_home, _g) = isolated_env();
        let bad = parse_args(&["--from".into(), "vv1.2.3".into(), "--to".into(), "1.2.4".into()]);
        assert!(run_with(&bad, &OkFetcher::new("1.2.4", ""), &mut Vec::new()).is_err());
        for (flag, expected) in [
            ("--notes", "Migration notes for v1.2.3 -> v1.2.4"),
            ("--check-only", "Installed: v1.2.3"),
        ] {
            let args = ["--from", "V1.2.3", "--to", "v1.2.4", flag].map(String::from);
            let args = parse_args(&args);
            let mut out = Vec::new();
            run_with(&args, &OkFetcher::new("1.2.4", ""), &mut out).unwrap();
            let text = String::from_utf8(out).unwrap();
            assert!(text.contains(expected), "{text}");
            assert!(!text.contains("vv") && !text.contains("vV"), "{text}");
        }
    }

    #[test]
    fn a_failed_optional_broker_is_a_warning_not_a_failed_upgrade() {
        let mut err = Vec::new();
        let outcome = optional_broker_outcome(
            Err(CliError::Other(
                "control broker activation failed [health-unreachable]: never healthy".to_owned(),
            )),
            &mut err,
        );
        assert_eq!(outcome, crate::install::ControlBrokerInstall::NotPresent);
        let err = String::from_utf8(err).unwrap();
        assert!(err.starts_with("warning: Pulp CLI upgraded, but control broker activation failed"));
        assert!(err.contains("pulp doctor --only 'Control broker'"));

        let mut quiet = Vec::new();
        let outcome = optional_broker_outcome(
            Ok(crate::install::ControlBrokerInstall::Created),
            &mut quiet,
        );
        assert_eq!(outcome, crate::install::ControlBrokerInstall::Created);
        assert!(quiet.is_empty());
    }

    #[test]
    fn install_guard_preserves_check_only_and_orders_prereleases() {
        let (home, _g) = isolated_env();
        let fake = OkFetcher::new("0.0.0", "");
        let args = parse_args(&["--check-only".into(), "--install".into(), "--json".into()]);
        let mut out = Vec::new();
        run_with(&args, &fake, &mut out).unwrap();
        let report: Value = serde_json::from_slice(&out).unwrap();
        assert_eq!(report["latest"], "0.0.0");
        assert_eq!(report["is_newer"], false);
        assert!(!home.path().join("pending-upgrade").exists());

        let install = UpgradeArgs {
            install: true,
            force_refresh: true,
            ..Default::default()
        };
        for (running, target, refuse) in [
            ("v1.311.0-rc.1", "V1.310.0", true),
            ("1.311.0-rc.1", "1.311.0", false),
            ("1.311.0-rc.10", "1.311.0-rc.2", true),
            ("1.311.0", "1.311.0-rc.1", true),
            ("V1.311.0+local", "v1.310.0", true),
            ("1.311.0+local", "1.311.0+ci", false),
            ("1.311.0-dev", "1.310.0", false),
            ("1.311.0", "1.310.0-dev", true),
            ("unknown", "1.310.0", true),
        ] {
            let fake = OkFetcher::new(target, "");
            let selected = discover(&install, &fake, &mut Vec::new(), Some(running));
            if refuse {
                assert!(selected.unwrap_err().to_string().contains("--install --to"));
            } else {
                assert_eq!(selected.unwrap().latest_version, target.strip_prefix(['v', 'V']).unwrap_or(target));
            }
        }
    }

    #[test]
    fn check_only_orders_release_candidates_and_caches_valid_discovery() {
        let (_home, _g) = isolated_env();
        for (from, to, newer) in [("1.311.0-rc.1", "V1.311.0", true),
            ("1.311.0-rc.2", "1.311.0-rc.10", true), ("1.311.0", "1.311.0-rc.1", false)] {
            let args = UpgradeArgs { check_only: true, json: true, force_refresh: true,
                from_override: Some(from.into()), ..Default::default() };
            let mut out = Vec::new();
            do_check_only(&args, &OkFetcher::new(to, ""), &mut out).unwrap();
            assert_eq!(serde_json::from_slice::<Value>(&out).unwrap()["is_newer"], newer);
            assert_eq!(update::read_cache(&update::cache_path().unwrap()).unwrap().unwrap().latest_version,
                to.strip_prefix('V').unwrap_or(to));
        }
    }

    #[test]
    fn release_reports_and_notes_validate_identities() {
        let (_home, _guard) = isolated_env();
        for (from, expected) in [
            ("1.312.0-dev", "A newer release is available."),
            ("v1.312.0", "You're on the latest release."),
            ("1.313.0", "You're ahead of the latest release."),
            ("unknown", "Cannot compare release versions."),
        ] {
            std::env::set_var("PULP_RS_CLI_VERSION", from);
            let args = parse_args(&["--to".into(), "V1.312.0".into()]);
            let mut out = Vec::new();
            do_check_only(&args, &OkFetcher::new("", ""), &mut out).unwrap();
            assert!(String::from_utf8(out).unwrap().contains(expected));
        }
        for (from, to) in [("vv1.312.0", "1.312.0"), ("1.311.0", "vv1.312.0")] {
            let args = parse_args(&["--from".into(), from.into(), "--to".into(), to.into()]);
            assert!(do_notes(&args, &mut Vec::new()).is_err());
        }
    }

    #[cfg(unix)]
    #[test]
    fn install_protects_the_running_launcher_and_allows_repairs_and_pins() {
        use std::fs;
        use std::os::unix::fs::PermissionsExt;
        let running = crate::build_info::baked_cli_version();
        let version = update::release_version(running).unwrap();
        let newer = format!("{}.0.0", version.major + 1);
        let protect = version.pre.as_str() != "dev";
        let script = |prefix: &str, value: &str| {
            format!("#!/bin/sh\n: > \"$0.ran\"\necho '{prefix}{value}'\n")
        };
        struct Replacing<'a>(&'a str, &'a std::path::Path, &'a str);
        impl Fetcher for Replacing<'_> {
            fn fetch_latest_release(&self, repo: &str) -> Result<update::FetchResult> {
                fs::write(self.1, self.2).unwrap();
                OkFetcher::new(self.0, "").fetch_latest_release(repo)
            }
        }
        // A destination other than the running version appears during the fetch.
        for (target, pin, destination, complete, refuse) in [
            ("0.0.0", false, running, true, protect),
            (newer.as_str(), false, running, true, false),
            (running, false, running, true, false),
            ("0.0.0", true, running, true, false),
            ("v1.311.0", true, running, true, false),
            ("V1.311.0", true, running, true, false),
            ("vv1.311.0", true, running, true, true),
            ("", false, running, true, true),
            ("vv1.311.0", false, running, true, true),
            (newer.as_str(), false, running, false, true),
            (newer.as_str(), false, "9999.0.0", true, true),
            ("1.311.0", true, "9999.0.0", true, false),
        ] {
            let (home, _g) = isolated_env();
            let incoming = tempfile::tempdir().unwrap();
            std::env::set_var("PULP_UPGRADE_INSTALL_TARBALL_DIR", incoming.path());
            std::env::set_var("PULP_RS_CLI_VERSION", "0.0.0");
            let tools = [("pulp", ""), ("pulp-cpp", "Pulp SDK version: "), ("pulp-mcp", "pulp-mcp ")];
            let bare = target.strip_prefix(['v', 'V']).unwrap_or(target);
            for (name, prefix) in tools {
                for (dir, value) in [(home.path(), running), (incoming.path(), bare)] {
                    let path = dir.join(name);
                    fs::write(&path, script(prefix, value)).unwrap();
                    fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
                }
            }
            if !complete { fs::remove_file(incoming.path().join("pulp-mcp")).unwrap(); }
            let path = update::cache_path().unwrap();
            let old = update::CacheEntry { latest_version: "99999.0.0-rc.1".into(), ..Default::default() };
            update::write_cache(&path, &old).unwrap();
            let before = fs::read(&path).unwrap();
            let args = UpgradeArgs {
                install: true,
                from_override: Some("0.0.0".into()),
                to_override: pin.then(|| target.to_owned()),
                ..Default::default()
            };
            let launcher = home.path().join("pulp");
            let replacement = script("", destination);
            let fetcher = Replacing(target, &launcher, &replacement);
            let result = install_at(&args, &fetcher, &mut Vec::new(), Some(launcher.clone()));
            assert_eq!(result.is_err(), refuse, "{target} {destination} {result:?}");
            if refuse {
                assert_eq!(fs::read(&path).unwrap(), before);
                assert!(!home.path().join(".pulp-upgrade.lock").exists());
            } else {
                let cache = update::read_cache(&path).unwrap().unwrap();
                assert!(cache.last_check_epoch_sec > 0);
                assert_eq!(cache.latest_version, if pin { "99999.0.0-rc.1" } else { bare });
            }
            assert!(!home.path().join("pulp.ran").exists());
            for (name, prefix) in tools {
                let installed = if name == "pulp" { destination } else { running };
                let expected = if refuse { script(prefix, installed).into_bytes() }
                    else { fs::read(incoming.path().join(name)).unwrap() };
                assert_eq!(fs::read(home.path().join(name)).unwrap(), expected);
            }
        }
    }

    #[test]
    fn install_keeps_the_fetched_release_if_cache_write_fails() {
        let (td, _g) = isolated_env();
        // A directory at the temporary file path reliably blocks the
        // best-effort cache write. The dry run still has its exact release.
        std::fs::create_dir(td.path().join("update-cache.json.tmp")).unwrap();
        let fake = OkFetcher::new(crate::build_info::baked_cli_version(), "https://x");
        let args = UpgradeArgs {
            install: true,
            json: true,
            ..Default::default()
        };
        let mut out = Vec::new();
        run_with(&args, &fake, &mut out).unwrap();
        assert_eq!(fake.calls.get(), 1);
        assert_eq!(
            serde_json::from_slice::<Value>(&out).unwrap()["latest"],
            crate::build_info::baked_cli_version()
        );
        assert!(!td.path().join("update-cache.json").exists());
        assert!(td.path().join("pending-upgrade").exists());
    }

    #[test]
    fn install_dry_run_writes_pending_marker() {
        let (td, _g) = isolated_env();
        // PULP_UPGRADE_INSTALL_DRY_RUN=1 is set by isolated_env() so
        // the install short-circuits to the marker-only flow.
        let fake = OkFetcher::new(crate::build_info::baked_cli_version(), "https://x");
        let args = UpgradeArgs {
            install: true,
            ..Default::default()
        };
        let mut buf = Vec::new();
        run_with(&args, &fake, &mut buf).unwrap();
        let marker = td.path().join("pending-upgrade");
        assert!(marker.exists(), "dry-run install must leave the marker");
    }

    /// Real install path via the tarball-dir test seam — no network,
    /// no extraction, but the dual-binary swap logic runs end-to-end.
    /// Verifies that `pulp`, `pulp-cpp`, and `pulp-mcp` all land in the
    /// planned destinations and the legacy delegate path is no longer touched.
    #[test]
    fn install_replaces_release_binaries_via_tarball_dir_seam() {
        let (_td, _g) = isolated_env();
        // Pre-populate the cache with a "newer" version so the
        // discovery step picks it up.
        let fake = OkFetcher::new("0.50.0", "https://x");

        // Stage a fake archive containing the release binaries.
        let archive_dir = tempfile::tempdir().unwrap();
        std::fs::write(
            archive_dir.path().join(crate::install::pulp_basename()),
            b"new-pulp-bytes",
        )
        .unwrap();
        std::fs::write(
            archive_dir.path().join(crate::install::cpp_basename()),
            b"new-cpp-bytes",
        )
        .unwrap();
        std::fs::write(
            archive_dir.path().join(crate::install::mcp_basename()),
            b"new-mcp-bytes",
        )
        .unwrap();

        // Stage a fake "current install" — release binaries on disk
        // somewhere away from the test binary.
        let bin_dir = tempfile::tempdir().unwrap();
        let pulp_dst = bin_dir.path().join(crate::install::pulp_basename());
        let cpp_dst = bin_dir.path().join(crate::install::cpp_basename());
        let mcp_dst = bin_dir.path().join(crate::install::mcp_basename());
        std::fs::write(&pulp_dst, b"old-pulp").unwrap();
        std::fs::write(&cpp_dst, b"old-cpp").unwrap();
        std::fs::write(&mcp_dst, b"old-mcp").unwrap();

        // Hand-build a plan pointing at our staged paths so we don't
        // touch the test binary.
        let plan = crate::install::InstallPlan {
            version: "0.50.0".into(),
            url: "ignored".into(),
            asset: "ignored".into(),
            self_path: pulp_dst.clone(),
            cpp_path: Some(cpp_dst.clone()),
            mcp_path: Some(mcp_dst.clone()),
            is_zip: false,
        };
        // Drive the install module directly — the tarball-dir env
        // seam is exercised by the upgrade.rs orchestrator above; here
        // we pin the dual-binary contract explicitly without booting
        // the discovery path twice.
        let archive = crate::install::locate_binaries_in_archive(archive_dir.path()).unwrap();
        let report = crate::install::install_extracted(&plan, &archive).unwrap();

        assert!(report.pulp_replaced);
        assert!(report.cpp_replaced);
        assert!(report.mcp_replaced);
        assert_eq!(std::fs::read(&pulp_dst).unwrap(), b"new-pulp-bytes");
        assert_eq!(std::fs::read(&cpp_dst).unwrap(), b"new-cpp-bytes");
        assert_eq!(std::fs::read(&mcp_dst).unwrap(), b"new-mcp-bytes");
        // No `pending-upgrade` marker should be written when the real
        // install path runs.
        let _ = fake; // silence unused warning
    }

    #[test]
    fn selection_prefers_explicit_target_and_never_fetches() {
        let (_td, _g) = isolated_env();
        let args = UpgradeArgs {
            to_override: Some("0.99.0".into()),
            ..Default::default()
        };
        let fake = OkFetcher::new("0.97.0", "https://x");
        let selected = do_check_only(&args, &fake, &mut Vec::new()).unwrap();
        assert_eq!(selected, "0.99.0");
        assert_eq!(fake.calls.get(), 0);
    }

    #[test]
    fn selection_refuses_an_empty_release() {
        let (_td, _g) = isolated_env();
        let fake = OkFetcher::new("", "");
        let err = do_check_only(&UpgradeArgs::default(), &fake, &mut Vec::new()).unwrap_err();
        assert!(err
            .to_string()
            .contains("invalid release version"));
    }

    #[test]
    fn selection_does_not_reread_an_older_cache_after_a_refresh() {
        let (td, _g) = isolated_env();
        let path = update::cache_path().unwrap();
        let old = update::CacheEntry {
            latest_version: "0.38.0".into(),
            ..Default::default()
        };
        update::write_cache(&path, &old).unwrap();
        std::fs::create_dir(td.path().join("update-cache.json.tmp")).unwrap();
        let fake = OkFetcher::new("0.40.0", "https://x");
        let args = UpgradeArgs {
            install: true,
            force_refresh: true,
            json: true,
            ..Default::default()
        };
        let mut out = Vec::new();
        let selected = do_check_only(&args, &fake, &mut out).unwrap();
        assert_eq!(selected, "0.40.0");
        assert_eq!(
            serde_json::from_slice::<Value>(&out).unwrap()["latest"],
            selected
        );
        assert_eq!(
            update::read_cache(&path).unwrap().unwrap().latest_version,
            "0.38.0"
        );
    }

    #[test]
    fn persist_successful_install_cache_records_target_release() {
        let (_td, _g) = isolated_env();
        let path = update::cache_path().unwrap();
        for (previous, url) in [("0.78.2", ""), ("99.0.0-dev", ""), ("vv1.312.0", ""),
            ("v1.312.0", "https://example.test/releases/tag/vv1.312.0")] {
            let old = update::CacheEntry { latest_version: previous.into(), release_notes_url: url.into(), ..Default::default() };
            update::write_cache(&path, &old).unwrap();
            if previous.starts_with("v") {
                assert_eq!(update::read_cache(&path).unwrap().unwrap().latest_version, "");
            }
            persist_successful_install_cache("0.78.3", None);
            let cache = update::read_cache(&path).unwrap().unwrap();
            assert_eq!(cache.latest_version, "0.78.3");
            assert_eq!(cache.banner_shown_for_version, "0.78.3");
            assert!(cache.last_check_epoch_sec > 0);
            assert!(cache.release_notes_url.ends_with("/releases/tag/v0.78.3"));
        }
    }

    #[test]
    fn persist_successful_install_cache_does_not_downgrade_newer_latest() {
        let (_td, _g) = isolated_env();
        let old = update::CacheEntry {
            schema: 1,
            last_check_epoch_sec: 42,
            latest_version: "0.78.4".to_owned(),
            release_notes_url: "https://github.com/danielraffel/pulp/releases/tag/v0.78.4"
                .to_owned(),
            banner_shown_for_version: "0.78.4".to_owned(),
        };
        update::write_cache(&update::cache_path().unwrap(), &old).unwrap();

        persist_successful_install_cache("0.78.2", None);

        let cache = update::read_cache(&update::cache_path().unwrap())
            .unwrap()
            .unwrap();
        assert_eq!(cache.latest_version, "0.78.4");
        assert_eq!(
            cache.release_notes_url,
            "https://github.com/danielraffel/pulp/releases/tag/v0.78.4"
        );
        assert_eq!(cache.banner_shown_for_version, "0.78.4");
        assert!(cache.last_check_epoch_sec >= 42);
    }

    // ── upgrade.rs parse + helper coverage ────────────────────────

    #[test]
    fn parse_args_default_is_empty() {
        let a = parse_args(&[]);
        assert!(!a.check_only);
        assert!(!a.notes);
        assert!(!a.json);
        assert!(!a.install);
        assert!(!a.force_refresh);
        assert!(a.from_override.is_none());
        assert!(a.to_override.is_none());
    }

    #[test]
    fn parse_args_collects_all_flags() {
        let a = parse_args(&[
            "--check-only".to_owned(),
            "--notes".to_owned(),
            "--json".to_owned(),
            "--install".to_owned(),
            "--from".to_owned(),
            "0.40.0".to_owned(),
            "--to".to_owned(),
            "0.41.0".to_owned(),
        ]);
        assert!(a.check_only);
        assert!(a.notes);
        assert!(a.json);
        assert!(a.install);
        assert_eq!(a.from_override.as_deref(), Some("0.40.0"));
        assert_eq!(a.to_override.as_deref(), Some("0.41.0"));
    }

    #[test]
    fn parse_args_ignores_unknowns_permissively() {
        // C++ side ignores unknown flags rather than erroring; the
        // Rust port mirrors that to keep the surface forgiving.
        let a = parse_args(&[
            "--check-only".to_owned(),
            "--unknown-flag".to_owned(),
            "garbage".to_owned(),
        ]);
        assert!(a.check_only);
    }

    #[test]
    fn parse_args_from_without_value_drops_silently() {
        // `--from` at end-of-args (no following token) shouldn't
        // set `from_override` and shouldn't panic — the parser
        // gates on `i + 1 < args.len()`.
        let a = parse_args(&["--from".to_owned()]);
        assert!(a.from_override.is_none());
    }

    #[test]
    fn parse_args_to_without_value_drops_silently() {
        let a = parse_args(&["--to".to_owned()]);
        assert!(a.to_override.is_none());
    }

    #[test]
    fn normalise_returns_raw_after_parse() {
        // `normalize` returns `SemverCompat::parse(v).raw` — i.e. the
        // raw input as-given when parseable, not a stripped form. The
        // function exists so callers can reject inputs that don't even
        // parse, while preserving the original spelling. (The actual
        // v-prefix-strip happens at compare time inside SemverCompat,
        // not at .raw extraction.)
        assert_eq!(normalize("1.2.3"), "1.2.3");
        assert_eq!(normalize("v1.2.3"), "v1.2.3");
    }

    #[test]
    fn normalise_returns_raw_for_non_semver() {
        // SemverCompat::parse leaves raw unchanged when it can't
        // parse a triple — surface the documented passthrough.
        let got = normalize("not-a-version");
        // Either empty or echoed back; we just assert no panic.
        let _ = got;
    }

    #[test]
    fn effective_installed_prefers_from_override() {
        let args = UpgradeArgs {
            from_override: Some("9.8.7".to_owned()),
            ..Default::default()
        };
        assert_eq!(effective_installed(&args), "9.8.7");
    }

    #[test]
    fn effective_installed_empty_from_override_falls_through_to_env() {
        let _l = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        // Empty string → not used, fall through to PULP_RS_CLI_VERSION
        // / baked version. Pin the env var to make this hermetic.
        std::env::set_var("PULP_RS_CLI_VERSION", "1.2.3");
        let args = UpgradeArgs {
            from_override: Some(String::new()),
            ..Default::default()
        };
        assert_eq!(effective_installed(&args), "1.2.3");
        std::env::remove_var("PULP_RS_CLI_VERSION");
    }

    #[test]
    fn effective_installed_falls_back_to_baked_version() {
        let _l = ENV_LOCK.lock().unwrap_or_else(|e| e.into_inner());
        std::env::remove_var("PULP_RS_CLI_VERSION");
        let args = UpgradeArgs::default();
        // Whatever the build baked in — we just assert non-empty.
        assert!(!effective_installed(&args).is_empty());
    }
}
