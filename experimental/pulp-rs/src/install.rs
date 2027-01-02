//! `pulp upgrade --install` — download + release-binary self-replace.
//!
//! In the release layout, the user-facing `pulp` is the Rust binary,
//! `pulp-cpp` is the C++ delegate, and `pulp-mcp` is the Claude Code
//! plugin's MCP server. The legacy C++ upgrade
//! path self-replaces the running binary with whatever is named `pulp`
//! in the release tarball; delegating to it would clobber `pulp-cpp`
//! and break the fallthrough chain.
//!
//! This module owns the install path on the Rust side. It downloads the
//! release tarball, extracts its binaries, and atomically replaces the
//! running `pulp` plus optional sibling payloads. Pre-swap single-binary
//! tarballs are handled too (no-op on missing sibling slots). The
//! post-release smoke job (release-cli.yml) verifies all release
//! binaries land.
//!
//! # Surface
//!
//! - [`upgrade_url_for`] — URL/asset builder; mirrors `pulp_upgrade_url_for`
//!   in `tools/cli/upgrade_url.hpp`. Test-friendly.
//! - [`current_platform`] / [`current_arch`] — match the C++ release
//!   asset naming convention (`x64` not `x86_64`).
//! - [`InstallPlan`] — what we're going to do, derived from version +
//!   running binary path.
//! - [`ExtractedArchive`] — what we found inside the archive.
//! - [`replace_binary_atomic`] — single-binary swap with rollback.
//! - [`install_extracted`] — apply release-binary replacements.
//! - [`fetch_and_extract`] — heavy live download path; shells out to
//!   `curl` + `tar` to avoid pulling in tar/flate2 deps.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::error::{CliError, Result};

#[path = "install_control_broker.rs"]
mod install_control_broker;
#[path = "install_import_design.rs"]
mod install_import_design;

use install_control_broker::{refuse_downgrade, InstallerLock as ControlBrokerInstallerLock};
pub use install_import_design::import_design_basename;

/// Download URL of any asset on the release tagged `v<version>`.
#[must_use]
pub fn release_asset_url(version: &str, asset: &str) -> String {
    let version = version.strip_prefix(['v', 'V']).unwrap_or(version);
    format!("https://github.com/Generous-Corp/pulp/releases/download/v{version}/{asset}")
}

/// Build the release-asset URL for a target. Mirrors the
/// `pulp::cli::pulp_upgrade_url_for` C++ helper character-for-character.
#[must_use]
pub fn upgrade_url_for(version: &str, platform: &str, arch: &str) -> (String, String) {
    let ext = if platform == "windows" {
        "zip"
    } else {
        "tar.gz"
    };
    let asset = format!("pulp-{platform}-{arch}.{ext}");
    let url = release_asset_url(version, &asset);
    (asset, url)
}

/// Checksum manifest the release workflow publishes beside every archive.
pub const MANIFEST_ASSET_NAME: &str = "SHA256SUMS";

/// A fresh directory only this user can enter, created exclusively under
/// `<pulp home>/tmp`. The checksum check and the extraction that follows it
/// must share a directory nobody else could have pre-created: a fixed name in
/// the shared system temp dir lets another local user swap the archive between
/// the two steps. The caller owns cleanup.
///
/// # Errors
///
/// [`CliError::Other`] when no private directory could be created.
pub fn private_temp_dir(prefix: &str) -> Result<PathBuf> {
    use std::collections::hash_map::RandomState;
    use std::hash::BuildHasher;

    let root = crate::config::pulp_home().map_or_else(std::env::temp_dir, |home| home.join("tmp"));
    let mut root_builder = fs::DirBuilder::new();
    root_builder.recursive(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::DirBuilderExt;
        root_builder.mode(0o700);
    }
    root_builder.create(&root).map_err(|e| {
        CliError::Other(format!(
            "could not create private temp root {}: {e}",
            root.display()
        ))
    })?;
    let nonce_source = RandomState::new();
    for attempt in 0u32..32 {
        let nonce = nonce_source.hash_one((std::process::id(), attempt, SystemTime::now()));
        let candidate = root.join(format!("{prefix}-{nonce:016x}"));
        let mut builder = fs::DirBuilder::new();
        #[cfg(unix)]
        {
            use std::os::unix::fs::DirBuilderExt;
            builder.mode(0o700);
        }
        match builder.create(&candidate) {
            Ok(()) => return Ok(candidate),
            Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {}
            Err(e) => {
                return Err(CliError::Other(format!(
                    "could not create private temp dir {}: {e}",
                    candidate.display()
                )))
            }
        }
    }
    Err(CliError::Other(format!(
        "could not create a private temp dir under {}",
        root.display()
    )))
}

/// The release product matrix, embedded so the floor the CLI enforces is the
/// one the release workflow publishes with. The matrix is the only place a
/// floor is written down.
const RELEASE_PRODUCT_MATRIX_JSON: &str =
    include_str!("../../../tools/scripts/release_product_matrix.json");

/// First release version whose publish step guaranteed `SHA256SUMS`. The
/// manifest is verified whenever it is present; this floor decides only what
/// a missing one means: releases at or above it are refused, older ones may
/// install unverified with a loud warning.
///
/// # Errors
///
/// [`CliError::Other`] when the embedded matrix lacks the floor.
pub fn checksum_manifest_floor() -> Result<String> {
    let matrix: serde_json::Value =
        serde_json::from_str(RELEASE_PRODUCT_MATRIX_JSON).map_err(|e| {
            CliError::Other(format!(
                "embedded release_product_matrix.json is not JSON: {e}"
            ))
        })?;
    matrix
        .get("checksum_manifest_floor")
        .and_then(serde_json::Value::as_str)
        .map(str::to_owned)
        .ok_or_else(|| {
            CliError::Other(
                "embedded release_product_matrix.json has no checksum_manifest_floor".into(),
            )
        })
}

/// The manifest entry whose filename equals `asset` exactly, as lowercase
/// hex. A malformed line, a duplicate entry, or a missing entry is an error:
/// the manifest must vouch for exactly one set of bytes under that name.
///
/// # Errors
///
/// [`CliError::Other`] naming the defect.
pub fn manifest_digest_for(manifest: &str, asset: &str) -> Result<String> {
    let mut found: Option<String> = None;
    for (index, raw) in manifest.lines().enumerate() {
        let line = raw.trim_end();
        if line.is_empty() {
            continue;
        }
        let bytes = line.as_bytes();
        let well_formed = bytes.len() >= 67
            && bytes[..64].iter().all(u8::is_ascii_hexdigit)
            && bytes[64] == b' '
            && (bytes[65] == b' ' || bytes[65] == b'*');
        if !well_formed {
            return Err(CliError::Other(format!(
                "malformed {MANIFEST_ASSET_NAME} line {}",
                index + 1
            )));
        }
        if &line[66..] != asset {
            continue;
        }
        if found.is_some() {
            return Err(CliError::Other(format!(
                "{MANIFEST_ASSET_NAME} lists {asset} more than once"
            )));
        }
        found = Some(line[..64].to_ascii_lowercase());
    }
    found.ok_or_else(|| CliError::Other(format!("{MANIFEST_ASSET_NAME} has no entry for {asset}")))
}

/// True when `version` is at or above `floor`. Pre-release and build
/// suffixes are dropped before comparing, matching the C++ verifier: an exact
/// floor pre-release sits at the floor, never below it. Unparsable input
/// counts as at-or-above so a malformed version never unlocks the legacy path.
#[must_use]
pub fn version_at_or_above(version: &str, floor: &str) -> bool {
    let parse = |s: &str| {
        semver::Version::parse(s.trim_start_matches(['v', 'V']))
            .ok()
            .map(|v| semver::Version::new(v.major, v.minor, v.patch))
    };
    match (parse(version), parse(floor)) {
        (Some(v), Some(f)) => v >= f,
        _ => true,
    }
}

/// Verdict of [`verify_release_archive`] for an archive that may be extracted.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ArchiveVerification {
    /// The archive's digest matches its manifest entry (lowercase hex).
    Verified(String),
    /// A pre-floor release with no manifest; the message says what was skipped.
    UnverifiedLegacy(String),
}

/// Decide whether `archive` (published as `asset` on release `version`) may be
/// extracted. `manifest` is the `SHA256SUMS` text fetched for that release,
/// or `None` when it could not be fetched.
///
/// # Errors
///
/// [`CliError::Other`] when the archive must not be extracted: no manifest at
/// or above the floor, no usable entry, or a digest mismatch.
pub fn verify_release_archive(
    archive: &Path,
    asset: &str,
    version: &str,
    floor: &str,
    manifest: Option<&str>,
) -> Result<ArchiveVerification> {
    let Some(manifest) = manifest else {
        if version_at_or_above(version, floor) {
            return Err(CliError::Other(format!(
                "could not fetch {MANIFEST_ASSET_NAME} for release v{version} (the release is \
                 missing it, or the download failed); releases from v{floor} onward must carry \
                 one, so {asset} was not extracted"
            )));
        }
        return Ok(ArchiveVerification::UnverifiedLegacy(format!(
            "release v{version} predates the {MANIFEST_ASSET_NAME} manifest (floor v{floor}); \
             {asset} was NOT verified before extraction"
        )));
    };
    let expected = manifest_digest_for(manifest, asset).map_err(|e| {
        CliError::Other(format!(
            "{e} on release v{version}; {asset} was not extracted"
        ))
    })?;
    let observed = crate::cmd::trace_fetch::sha256_hex(archive)?;
    if observed != expected {
        return Err(CliError::Other(format!(
            "SHA-256 mismatch for {asset} on release v{version}: expected {expected}, got \
             {observed}; the archive was not extracted"
        )));
    }
    Ok(ArchiveVerification::Verified(observed))
}

/// Fetch the release manifest to `dest`; `None` when it is absent or the
/// download fails (the caller decides what absence means for this version).
fn fetch_manifest(url: &str, dest: &Path) -> Option<String> {
    let dest_str = dest.to_str()?;
    let status = Command::new("curl")
        .args([
            "-fsL",
            "--connect-timeout",
            "5",
            "--max-time",
            "60",
            "-o",
            dest_str,
            url,
        ])
        .status()
        .ok()?;
    if !status.success() {
        return None;
    }
    fs::read_to_string(dest).ok()
}

/// Platform string used in release asset names. Matches the C++ side.
#[must_use]
pub fn current_platform() -> &'static str {
    if cfg!(target_os = "macos") {
        "darwin"
    } else if cfg!(target_os = "windows") {
        "windows"
    } else {
        "linux"
    }
}

/// Arch string used in release asset names. Matches the C++ side
/// (`x64` rather than `x86_64`).
#[must_use]
pub fn current_arch() -> &'static str {
    if cfg!(target_arch = "aarch64") {
        "arm64"
    } else if cfg!(target_arch = "x86_64") {
        "x64"
    } else {
        "unknown"
    }
}

/// Pulp binary basename for the running OS.
#[must_use]
pub fn pulp_basename() -> &'static str {
    if cfg!(target_os = "windows") {
        "pulp.exe"
    } else {
        "pulp"
    }
}

/// pulp-cpp binary basename for the running OS.
#[must_use]
pub fn cpp_basename() -> &'static str {
    if cfg!(target_os = "windows") {
        "pulp-cpp.exe"
    } else {
        "pulp-cpp"
    }
}

/// pulp-mcp binary basename for the running OS.
#[must_use]
pub fn mcp_basename() -> &'static str {
    if cfg!(target_os = "windows") {
        "pulp-mcp.exe"
    } else {
        "pulp-mcp"
    }
}

/// Control-broker service binary basename.
#[must_use]
pub const fn control_broker_basename() -> &'static str {
    "pulp-control-broker"
}

/// Broker-owned ordinary Standalone host executable basename.
#[must_use]
pub const fn control_standalone_host_basename() -> &'static str {
    "pulp-control-standalone-host"
}

/// Signed capability sidecar consumed by the broker before host launch.
#[must_use]
pub const fn control_standalone_manifest_basename() -> &'static str {
    "pulp-control-standalone-host.inspector-capabilities.json"
}

/// Runtime library shipped beside the broker-owned Standalone host on macOS.
#[must_use]
pub const fn control_standalone_runtime_basename() -> &'static str {
    "libwgpu_native.dylib"
}

/// The WebGPU runtime every release binary that renders links through
/// `@rpath` / `$ORIGIN` (`pulp-cpp`, `pulp-mcp`, `pulp-import-design`). It
/// ships flat beside them, and those binaries find it only there, so it is
/// ordinary CLI payload even when the broker transaction also pins it.
#[must_use]
pub const fn shared_runtime_basename() -> &'static str {
    if cfg!(target_os = "windows") {
        "wgpu_native.dll"
    } else if cfg!(target_os = "macos") {
        "libwgpu_native.dylib"
    } else {
        "libwgpu_native.so"
    }
}

/// Resolve the running binary's filesystem path (i.e. the file we
/// will overwrite). Wraps `std::env::current_exe` with a friendlier
/// error.
///
/// # Errors
///
/// [`CliError::Other`] when the OS can't tell us our own path.
pub fn current_executable_path() -> Result<PathBuf> {
    std::env::current_exe()
        .map_err(|e| CliError::Other(format!("could not resolve current binary path: {e}")))
}

/// Sibling `pulp-cpp` path next to `self_path`. Returns `None` only if
/// `self_path` has no parent (which shouldn't happen for a real
/// executable resolved by `current_exe`).
#[must_use]
pub fn sibling_cpp_path(self_path: &Path) -> Option<PathBuf> {
    self_path.parent().map(|p| p.join(cpp_basename()))
}

/// Sibling `pulp-mcp` path next to `self_path`. Returns `None` only if
/// `self_path` has no parent.
#[must_use]
pub fn sibling_mcp_path(self_path: &Path) -> Option<PathBuf> {
    self_path.parent().map(|p| p.join(mcp_basename()))
}

/// Top-level plan: where the binaries should land, what we're going to
/// fetch. Pure data — no I/O.
#[derive(Debug, Clone)]
pub struct InstallPlan {
    pub version: String,
    pub url: String,
    pub asset: String,
    pub self_path: PathBuf,
    /// Sibling `pulp-cpp` path. Present whenever `self_path` has a
    /// parent (always, in practice). If the file at this path doesn't
    /// exist, [`install_extracted`] still drops the new pulp-cpp here
    /// so the post-swap layout converges on first upgrade.
    pub cpp_path: Option<PathBuf>,
    /// Sibling `pulp-mcp` path. Present whenever `self_path` has a
    /// parent. If the file at this path doesn't exist,
    /// [`install_extracted`] still drops the new pulp-mcp here so
    /// self-updated installs match fresh release installs.
    pub mcp_path: Option<PathBuf>,
    pub is_zip: bool,
}

impl InstallPlan {
    /// Construct from a version string, resolving platform / arch / paths
    /// from the running process.
    ///
    /// # Errors
    ///
    /// Propagates [`current_executable_path`] failures.
    pub fn from_version(version: &str) -> Result<Self> {
        Ok(Self::for_launcher(version, Self::resolve_launcher()?))
    }

    pub(crate) fn resolve_launcher() -> Result<PathBuf> {
        // A writer must never fall back to the unresolved launcher alias.
        current_executable_path()?
            .canonicalize()
            .map_err(|e| CliError::Other(format!("could not resolve installation: {e}")))
    }

    pub(crate) fn for_launcher(version: &str, self_path: PathBuf) -> Self {
        let (asset, url) = upgrade_url_for(version, current_platform(), current_arch());
        let cpp_path = sibling_cpp_path(&self_path);
        let mcp_path = sibling_mcp_path(&self_path);
        Self {
            version: version.to_owned(),
            url,
            asset,
            self_path,
            cpp_path,
            mcp_path,
            is_zip: cfg!(target_os = "windows"),
        }
    }
}

/// Build the service-manager configuration for this installed CLI layout.
///
/// # Errors
///
/// Returns an error when `HOME` or the install root cannot be resolved.
pub fn control_broker_service_config_for_plan(
    plan: &InstallPlan,
    accept_custom_root: bool,
) -> Result<crate::control_broker_service::ControlBrokerServiceConfig> {
    let home = std::env::var_os("HOME")
        .filter(|value| !value.is_empty())
        .map(PathBuf::from)
        .ok_or_else(|| CliError::Other("control broker activation requires HOME".to_owned()))?;
    let bin = plan.self_path.parent().ok_or_else(|| {
        CliError::Other(format!(
            "could not resolve install directory for {}",
            plan.self_path.display()
        ))
    })?;
    let install_root = bin.parent().ok_or_else(|| {
        CliError::Other(format!(
            "could not resolve install root above {}",
            bin.display()
        ))
    })?;
    let health_working_dir = std::env::current_dir().unwrap_or_else(|_| home.clone());
    let mut config = crate::control_broker_service::ControlBrokerServiceConfig::canonical(
        &home,
        &plan.version,
        health_working_dir,
    );
    config.install_root = install_root.to_owned();
    config.accept_custom_root = accept_custom_root;
    Ok(config)
}

/// What we located inside the extracted archive.
#[derive(Debug, Clone)]
pub struct ExtractedArchive {
    pub root: PathBuf,
    pub new_pulp: PathBuf,
    /// Present only when the archive ships the dual-binary layout
    /// (post-swap releases). Pre-swap tarballs leave this `None`.
    pub new_cpp: Option<PathBuf>,
    /// Present only when the archive ships the MCP server binary.
    /// Older tarballs leave this `None`.
    pub new_mcp: Option<PathBuf>,
    /// The shared WebGPU runtime ([`shared_runtime_basename`]), when shipped.
    pub shared_runtime: Option<PathBuf>,
    /// Health-only local broker service shipped by Darwin release archives.
    pub new_control_broker: Option<PathBuf>,
    /// Dedicated broker-owned ordinary Standalone control host.
    pub new_control_standalone_host: Option<PathBuf>,
    /// Capability sidecar for the dedicated Standalone control host.
    pub new_control_standalone_manifest: Option<PathBuf>,
    /// GPU/view runtime pinned as part of the Standalone host closure.
    pub new_control_standalone_runtime: Option<PathBuf>,
    /// Browser-solved design import helper and its required JS runtime.
    pub new_import_design: Option<PathBuf>,
    /// Extracted `browser_capture/` runtime directory, when shipped.
    pub browser_capture_runtime: Option<PathBuf>,
    /// Materialized JSX runtime contract coupled to the browser-capture runtime.
    pub materialized_binding_contract: Option<PathBuf>,
}

/// Look in `root` for the new `pulp` and optional sibling binaries.
/// `pulp` is required; `pulp-cpp` and `pulp-mcp` are best-effort so
/// older tarballs still flow through this code path.
///
/// # Errors
///
/// [`CliError::Other`] if the archive is missing the `pulp` binary.
pub fn locate_binaries_in_archive(root: &Path) -> Result<ExtractedArchive> {
    let pulp_path = root.join(pulp_basename());
    if !pulp_path.is_file() {
        return Err(CliError::Other(format!(
            "extracted archive at {} does not contain a {} binary",
            root.display(),
            pulp_basename()
        )));
    }
    let cpp_path = root.join(cpp_basename());
    let new_cpp = if cpp_path.is_file() {
        Some(cpp_path)
    } else if cpp_path.exists() {
        return Err(CliError::Other(format!(
            "extracted archive contains a non-file {} entry",
            cpp_basename()
        )));
    } else {
        None
    };
    let mcp_path = root.join(mcp_basename());
    let new_mcp = if mcp_path.is_file() {
        Some(mcp_path)
    } else if mcp_path.exists() {
        return Err(CliError::Other(format!(
            "extracted archive contains a non-file {} entry",
            mcp_basename()
        )));
    } else {
        None
    };
    let control_broker_path = root.join(control_broker_basename());
    let new_control_broker = if control_broker_path.is_file() {
        Some(control_broker_path)
    } else if control_broker_path.exists() {
        return Err(CliError::Other(format!(
            "extracted archive contains a non-file {} entry",
            control_broker_basename()
        )));
    } else {
        None
    };
    let standalone_host_path = root.join(control_standalone_host_basename());
    let standalone_manifest_path = root.join(control_standalone_manifest_basename());
    let standalone_runtime_path = root.join(control_standalone_runtime_basename());
    let has_standalone_host = standalone_host_path.is_file();
    let has_standalone_manifest = standalone_manifest_path.is_file();
    let has_standalone_runtime = standalone_runtime_path.is_file();
    for (path, name) in [
        (&standalone_host_path, control_standalone_host_basename()),
        (
            &standalone_manifest_path,
            control_standalone_manifest_basename(),
        ),
        (
            &standalone_runtime_path,
            control_standalone_runtime_basename(),
        ),
    ] {
        if path.exists() && !path.is_file() {
            return Err(CliError::Other(format!(
                "extracted archive contains a non-file {name} entry"
            )));
        }
    }
    let has_standalone_payload = has_standalone_host || has_standalone_manifest;
    if has_standalone_payload
        && !(has_standalone_host
            && has_standalone_manifest
            && has_standalone_runtime
            && new_control_broker.is_some())
    {
        return Err(CliError::Other(
            "control broker release payload must contain Standalone host, capability manifest, and runtime library together"
                .to_owned(),
        ));
    }
    let import_design = install_import_design::locate_payload(root)?;
    let shared_runtime_path = root.join(shared_runtime_basename());
    if shared_runtime_path.exists() && !shared_runtime_path.is_file() {
        return Err(CliError::Other(format!(
            "extracted archive contains a non-file {} entry",
            shared_runtime_basename()
        )));
    }
    Ok(ExtractedArchive {
        root: root.to_owned(),
        new_pulp: pulp_path,
        new_cpp,
        new_mcp,
        shared_runtime: shared_runtime_path.is_file().then_some(shared_runtime_path),
        new_control_broker,
        new_control_standalone_host: has_standalone_payload.then_some(standalone_host_path),
        new_control_standalone_manifest: has_standalone_payload.then_some(standalone_manifest_path),
        new_control_standalone_runtime: has_standalone_payload.then_some(standalone_runtime_path),
        new_import_design: import_design.helper,
        browser_capture_runtime: import_design.runtime,
        materialized_binding_contract: import_design.materialized_binding_contract,
    })
}

/// Replace `dst` with the contents of `src`, preserving exec perms on
/// Unix. The previous `dst` is renamed to `dst.bak` first; on copy
/// failure the backup is restored.
///
/// On Unix the rename-then-copy pattern works for the running
/// executable because the kernel keeps the original inode alive until
/// the process exits. On Windows, `std::fs::rename` uses
/// `MoveFileExW` with `MOVEFILE_REPLACE_EXISTING` semantics; the
/// running .exe can be renamed (sliding it out of the way) and a new
/// file written to the original path.
///
/// # Errors
///
/// [`CliError::Other`] for any rename / copy / chmod failure. Best-
/// effort backup cleanup; a lingering `.bak` next to the binary is
/// harmless and gets reused on the next upgrade.
pub fn replace_binary_atomic(dst: &Path, src: &Path) -> Result<()> {
    let backup = backup_path(dst);
    if backup.exists() {
        // Stale from a previous failed run.
        let _ = fs::remove_file(&backup);
    }
    fs::rename(dst, &backup).map_err(|e| {
        CliError::Other(format!(
            "could not move {} aside (to {}): {e}",
            dst.display(),
            backup.display()
        ))
    })?;
    if let Err(e) = copy_with_exec(src, dst) {
        // Roll back so the user is left with a working binary.
        let _ = fs::rename(&backup, dst);
        return Err(e);
    }
    // Best-effort cleanup. Windows may refuse if the old binary is
    // still mapped by the running process; that's fine — leave it
    // there for the next upgrade to clear.
    let _ = fs::remove_file(&backup);
    Ok(())
}

/// Install a brand-new binary (no existing file at `dst`). Used for
/// the pre-swap → post-swap transition where the sibling `pulp-cpp`
/// slot doesn't exist yet on the user's machine.
///
/// # Errors
///
/// [`CliError::Other`] for copy / chmod failure.
pub fn install_new_binary(dst: &Path, src: &Path) -> Result<()> {
    copy_with_exec(src, dst)
}

fn copy_with_exec(src: &Path, dst: &Path) -> Result<()> {
    fs::copy(src, dst).map_err(|e| {
        CliError::Other(format!(
            "could not copy {} to {}: {e}",
            src.display(),
            dst.display()
        ))
    })?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(dst, fs::Permissions::from_mode(0o755))
            .map_err(|e| CliError::Other(format!("could not chmod {}: {e}", dst.display())))?;
    }
    Ok(())
}

fn backup_path(p: &Path) -> PathBuf {
    let mut s = p.as_os_str().to_owned();
    s.push(".bak");
    PathBuf::from(s)
}

/// Refuse to install on top of a cargo build-artifact path. Real
/// installations never live under a directory called `target/` —
/// that's a cargo convention. This guard prevents an errant test
/// invocation from downloading a release tarball and overwriting the
/// running test binary or `target/release/pulp` (we lost the dev
/// loop to this exact mistake on first prototype). Set
/// `PULP_UPGRADE_INSTALL_LIVE=1` to override (e.g. for sandbox-e2e
/// runs that explicitly want to test the real swap path on a fake
/// install layout).
#[must_use]
pub fn looks_like_build_artifact(p: &Path) -> bool {
    // `cargo-target` is the CMake build's CARGO_TARGET_DIR, which is also
    // where ctest runs the crate's integration tests from.
    p.components()
        .any(|c| c.as_os_str() == "target" || c.as_os_str() == "cargo-target")
}

/// Pre-flight: refuse to install if the running binary lives under a
/// cargo `target/` directory. Call this BEFORE any download or
/// extraction so an accidental cargo-test invocation fails fast
/// without burning a network round-trip (or worse, half-completing
/// an install).
///
/// # Errors
///
/// [`CliError::Other`] when `plan.self_path` is under `target/` and
/// `PULP_UPGRADE_INSTALL_LIVE=1` is not set.
pub fn check_build_artifact_guard(plan: &InstallPlan) -> Result<()> {
    check_launcher_path(&plan.self_path)
}

pub(crate) fn check_launcher_path(path: &Path) -> Result<()> {
    if looks_like_build_artifact(path)
        && std::env::var("PULP_UPGRADE_INSTALL_LIVE").ok().as_deref() != Some("1")
    {
        return Err(CliError::Other(format!(
            "refusing to install over a cargo build artifact at {}. \
             Set PULP_UPGRADE_INSTALL_LIVE=1 to override (or \
             PULP_UPGRADE_INSTALL_DRY_RUN=1 to skip the install path \
             entirely).",
            path.display()
        )));
    }
    Ok(())
}

/// One staged payload and its retained rollback backup.
#[derive(Debug)]
struct PublishedInstallPath {
    destination: PathBuf,
    backup: PathBuf,
    had_previous: bool,
}

fn create_unique_install_transaction(install_dir: &Path) -> Result<PathBuf> {
    static SEQUENCE: AtomicU64 = AtomicU64::new(0);
    for _ in 0..64 {
        let tick = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let sequence = SEQUENCE.fetch_add(1, Ordering::Relaxed);
        let candidate = install_dir.join(format!(
            ".pulp-upgrade-install-{}-{tick}-{sequence}",
            std::process::id()
        ));
        match fs::create_dir(&candidate) {
            Ok(()) => return Ok(candidate),
            Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
            Err(error) => {
                return Err(CliError::Other(format!(
                    "could not create upgrade transaction directory {}: {error}",
                    candidate.display()
                )));
            }
        }
    }
    Err(CliError::Other(
        "could not allocate a unique upgrade transaction directory".into(),
    ))
}

fn install_path_entry_exists(path: &Path) -> bool {
    fs::symlink_metadata(path).is_ok()
}

fn remove_install_path_best_effort(path: &Path) {
    if path.is_dir() {
        let _ = fs::remove_dir_all(path);
    } else {
        let _ = fs::remove_file(path);
    }
}

fn publish_install_staged(
    staged: &Path,
    destination: &Path,
    backup: &Path,
    preserve_transaction_for_recovery: &mut bool,
) -> Result<PublishedInstallPath> {
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent).map_err(|error| {
            CliError::Other(format!(
                "could not create install directory {}: {error}",
                parent.display()
            ))
        })?;
    }
    let had_previous = install_path_entry_exists(destination);
    if had_previous {
        fs::rename(destination, backup).map_err(|error| {
            CliError::Other(format!(
                "could not stage replacement of {}: {error}",
                destination.display()
            ))
        })?;
    }
    if let Err(error) = fs::rename(staged, destination) {
        if had_previous && fs::rename(backup, destination).is_err() {
            *preserve_transaction_for_recovery = true;
        }
        return Err(CliError::Other(format!(
            "could not install {}: {error}",
            destination.display()
        )));
    }
    Ok(PublishedInstallPath {
        destination: destination.to_owned(),
        backup: backup.to_owned(),
        had_previous,
    })
}

fn rollback_install_published(published: &mut Vec<PublishedInstallPath>) -> bool {
    let mut rollback_failed = false;
    while let Some(path) = published.pop() {
        if install_path_entry_exists(&path.destination) {
            let is_directory = fs::symlink_metadata(&path.destination)
                .map(|metadata| metadata.file_type().is_dir())
                .unwrap_or(false);
            let remove_result = if is_directory {
                fs::remove_dir_all(&path.destination)
            } else {
                fs::remove_file(&path.destination)
            };
            if remove_result.is_err() {
                rollback_failed = true;
                continue;
            }
        }
        if path.had_previous && fs::rename(&path.backup, &path.destination).is_err() {
            rollback_failed = true;
        }
    }
    rollback_failed
}

// Reserve one installation, including rollback. Never retire another
// process's reservation or guess whether an interrupted swap committed.
#[derive(Debug)]
struct UpgradeReservation(PathBuf);

impl Drop for UpgradeReservation {
    fn drop(&mut self) {
        let _ = fs::remove_dir(&self.0);
    }
}

fn reserve_installation(root: &Path) -> Result<UpgradeReservation> {
    let lock = root.join(".pulp-upgrade.lock");
    fs::create_dir(&lock).map_err(|error| CliError::Other(format!(
        "Cannot reserve {}: {error}. Wait for any active upgrade. If it stopped, preserve the transaction backups, inspect the installed tools, then remove only the empty lock directory and retry.",
        lock.display()
    )))?;
    Ok(UpgradeReservation(lock))
}

// Check parents from the install root down. Never follow a link into an
// unrelated tree when publishing a nested payload.
fn check_destination(root: &Path, dst: &Path, directory: bool) -> Result<()> {
    let unsafe_entry = |path: &Path| {
        CliError::Other(format!(
            "Unsafe tool destination {}. No tools were replaced. \
             Move the conflicting entry aside and retry.",
            path.display()
        ))
    };
    let relative = dst.strip_prefix(root).map_err(|_| unsafe_entry(dst))?;
    if relative.as_os_str().is_empty() {
        return Err(unsafe_entry(dst));
    }
    let mut path = root.to_path_buf();
    for component in relative.components() {
        let std::path::Component::Normal(name) = component else {
            return Err(unsafe_entry(dst));
        };
        path.push(name);
        let want_dir = path != dst || directory;
        let runtime = !want_dir && path == root.join(shared_runtime_basename());
        match fs::symlink_metadata(&path) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => continue,
            Ok(m) if (want_dir && m.is_dir()) || (!want_dir && m.is_file()) => continue,
            // Rename the old runtime link into backup without following it.
            Ok(m) if runtime && m.is_symlink() => continue,
            _ => return Err(unsafe_entry(&path)),
        }
    }
    Ok(())
}

fn install_extracted_with_observer<F>(
    plan: &InstallPlan,
    archive: &ExtractedArchive,
    before_replace: impl FnOnce() -> Result<()>,
    mut observe_published: F,
) -> Result<(InstallReport, UpgradeReservation)>
where
    F: FnMut(&Path) -> Result<()>,
{
    check_build_artifact_guard(plan)?;
    let install_dir = plan.self_path.parent().ok_or_else(|| {
        CliError::Other(format!(
            "could not resolve install directory for {}",
            plan.self_path.display()
        ))
    })?;
    if !fs::symlink_metadata(install_dir).is_ok_and(|m| m.is_dir()) {
        return Err(CliError::Other(format!(
            "Unsafe installation directory {}",
            install_dir.display()
        )));
    }
    let reservation = reserve_installation(install_dir)?;
    before_replace()?;
    let transaction = create_unique_install_transaction(install_dir)?;
    let staged_root = transaction.join("payloads");
    let backup_root = transaction.join("backups");
    if let Err(error) = fs::create_dir_all(&staged_root) {
        remove_install_path_best_effort(&transaction);
        return Err(CliError::Other(format!(
            "could not create upgrade staging directory {}: {error}",
            staged_root.display()
        )));
    }
    if let Err(error) = fs::create_dir(&backup_root) {
        remove_install_path_best_effort(&transaction);
        return Err(CliError::Other(format!(
            "could not create upgrade backup directory {}: {error}",
            backup_root.display()
        )));
    }

    let staged = (|| -> Result<(Vec<(PathBuf, PathBuf)>, bool, bool, bool, bool)> {
        let stage_file = |relative: &str, source: &Path| -> Result<PathBuf> {
            let staged = staged_root.join(relative);
            copy_with_exec(source, &staged)?;
            Ok(staged)
        };
        let mut payloads: Vec<(PathBuf, PathBuf)> = Vec::new();
        let pulp_staged = stage_file(pulp_basename(), &archive.new_pulp)?;
        payloads.push((pulp_staged, plan.self_path.clone()));

        let cpp_was_present = plan
            .cpp_path
            .as_deref()
            .map(install_path_entry_exists)
            .unwrap_or(false);
        let cpp_included = plan.cpp_path.is_some() && archive.new_cpp.is_some();
        if let (Some(cpp_dst), Some(new_cpp)) =
            (plan.cpp_path.as_deref(), archive.new_cpp.as_deref())
        {
            payloads.push((stage_file(cpp_basename(), new_cpp)?, cpp_dst.to_owned()));
        }
        let mcp_was_present = plan
            .mcp_path
            .as_deref()
            .map(install_path_entry_exists)
            .unwrap_or(false);
        let mcp_included = plan.mcp_path.is_some() && archive.new_mcp.is_some();
        if let (Some(mcp_dst), Some(new_mcp)) =
            (plan.mcp_path.as_deref(), archive.new_mcp.as_deref())
        {
            payloads.push((stage_file(mcp_basename(), new_mcp)?, mcp_dst.to_owned()));
        }
        if let Some(new_runtime) = archive.shared_runtime.as_deref() {
            payloads.push((
                stage_file(shared_runtime_basename(), new_runtime)?,
                install_dir.join(shared_runtime_basename()),
            ));
        }
        if let (Some(new_import), Some(runtime), Some(contract)) = (
            archive.new_import_design.as_deref(),
            archive.browser_capture_runtime.as_deref(),
            archive.materialized_binding_contract.as_deref(),
        ) {
            install_import_design::stage_payload(&staged_root, new_import, runtime, contract)?;
            payloads.push((
                staged_root.join("browser_capture-v1"),
                install_dir.join("browser_capture-v1"),
            ));
            payloads.push((
                staged_root
                    .join("jsx-runtime")
                    .join("materialized_binding_contract.mjs"),
                install_dir
                    .join("jsx-runtime")
                    .join("materialized_binding_contract.mjs"),
            ));
            payloads.push((
                staged_root.join(import_design_basename()),
                install_dir.join(import_design_basename()),
            ));
        }
        for (staged, destination) in &payloads {
            let kind =
                fs::symlink_metadata(staged).map_err(|e| CliError::io(staged.as_path(), e))?;
            check_destination(install_dir, destination, kind.is_dir())?;
        }
        if cfg!(target_os = "macos") && archive.new_control_broker.is_some() {
            check_destination(
                install_dir,
                &install_dir.join(control_broker_basename()),
                false,
            )?;
            if let (Some(host), Some(manifest), Some(runtime)) = (
                &archive.new_control_standalone_host,
                &archive.new_control_standalone_manifest,
                &archive.new_control_standalone_runtime,
            ) {
                for (_, name, _, _) in control_companions(host, manifest, runtime) {
                    check_destination(install_dir, &install_dir.join(name), false)?;
                }
            }
        }
        Ok((
            payloads,
            cpp_was_present,
            mcp_was_present,
            cpp_included,
            mcp_included,
        ))
    })();
    let (mut payloads, cpp_was_present, mcp_was_present, cpp_included, mcp_included) = match staged
    {
        Ok(staged) => staged,
        Err(error) => {
            remove_install_path_best_effort(&transaction);
            return Err(error);
        }
    };

    // Publish siblings first and the running binary last. Every publication
    // remains backed up until the whole set commits successfully.
    payloads.sort_by_key(|(_, destination)| destination == &plan.self_path);
    let contract_parent = install_dir.join("jsx-runtime");
    let contract_parent_existed = install_path_entry_exists(&contract_parent);
    let mut published = Vec::new();
    let mut preserve_transaction_for_recovery = false;
    let result = (|| -> Result<()> {
        for (index, (staged, destination)) in payloads.iter().enumerate() {
            let backup = backup_root.join(format!(
                "{index}-{}",
                destination.file_name().unwrap().to_string_lossy()
            ));
            let published_path = publish_install_staged(
                staged,
                destination,
                &backup,
                &mut preserve_transaction_for_recovery,
            )?;
            published.push(published_path);
            observe_published(destination)?;
        }
        Ok(())
    })();
    if let Err(error) = result {
        let rollback_failed = rollback_install_published(&mut published);
        if !rollback_failed && !preserve_transaction_for_recovery {
            remove_install_path_best_effort(&transaction);
        }
        if !contract_parent_existed {
            let _ = fs::remove_dir(&contract_parent);
        }
        return Err(error);
    }
    remove_install_path_best_effort(&transaction);

    let report = InstallReport {
        pulp_replaced: true,
        cpp_replaced: cpp_included && cpp_was_present,
        cpp_created: cpp_included && !cpp_was_present,
        mcp_replaced: mcp_included && mcp_was_present,
        mcp_created: mcp_included && !mcp_was_present,
    };
    Ok((report, reservation))
}

/// Apply the planned replacement as one transaction: all optional siblings,
/// runtimes, and the running `pulp` binary are staged before any live path is
/// published, and every prior path is restored when a later publication fails.
///
/// Callers should invoke [`check_build_artifact_guard`] before the download
/// step; this function repeats the guard before staging as defense in depth.
///
/// # Errors
///
/// [`CliError::Other`] for a build-artifact guard refusal or any staging,
/// publication, or rollback filesystem failure.
pub fn install_extracted(plan: &InstallPlan, archive: &ExtractedArchive) -> Result<InstallReport> {
    install_extracted_with_observer(plan, archive, || Ok(()), |_| Ok(())).map(|(report, _)| report)
}

// The broker also publishes the shared runtime. Retain the same reservation
// through its separate transaction, including any rollback.
pub(crate) fn install_with_broker(
    plan: &InstallPlan,
    archive: &ExtractedArchive,
    before_replace: impl FnOnce() -> Result<()>,
    broker: impl FnOnce() -> ControlBrokerInstall,
) -> Result<(InstallReport, ControlBrokerInstall)> {
    let (report, _reservation) = install_extracted_with_observer(plan, archive, before_replace, |_| Ok(()))?;
    Ok((report, broker()))
}

/// Result of reconciling the optional Darwin control-broker payload.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ControlBrokerInstall {
    /// The archive or target platform has no broker payload to install.
    NotPresent,
    /// A previous broker binary was atomically replaced.
    Replaced,
    /// The broker was installed into a previously empty sibling slot.
    Created,
}

/// Result of the one-time 0.794-to-broker-capable transition recovery.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LegacyControlBrokerRecovery {
    /// This platform, version, layout, or installed payload needs no recovery.
    NotNeeded,
    /// The exact installed release/root already made its single bounded attempt.
    AlreadyAttempted {
        /// Whether the recorded attempt completed successfully.
        succeeded: bool,
    },
    /// The missing broker was recovered from the exact installed release.
    Recovered,
}

/// Recover the first broker-bearing release after an older running upgrader
/// discarded the then-unknown broker member.
///
/// The caller supplies the archive fetch and service reconciliation seams. A
/// private marker is written before fetching, so a hard network or activation
/// failure cannot stall every subsequent CLI invocation. Explicit installer or
/// upgrade actions bypass this lazy transition API and may retry.
///
/// # Errors
///
/// Returns marker, archive-fetch, broker-install, or reconciliation errors.
pub fn recover_legacy_control_broker_once_with(
    plan: &InstallPlan,
    home: &Path,
    fetch: impl FnOnce() -> Result<ExtractedArchive>,
    reconcile: impl FnOnce(&Path, &mut dyn FnMut() -> Result<()>) -> Result<()>,
) -> Result<LegacyControlBrokerRecovery> {
    recover_legacy_control_broker_once_with_installer(plan, home, fetch, |plan, archive| {
        install_control_broker_with(plan, archive, reconcile)
    })
}

fn recover_legacy_control_broker_once_with_installer(
    plan: &InstallPlan,
    home: &Path,
    fetch: impl FnOnce() -> Result<ExtractedArchive>,
    install: impl FnOnce(&InstallPlan, &ExtractedArchive) -> Result<ControlBrokerInstall>,
) -> Result<LegacyControlBrokerRecovery> {
    use std::cmp::Ordering;

    if !cfg!(target_os = "macos") {
        return Ok(LegacyControlBrokerRecovery::NotNeeded);
    }
    let installed = crate::parse::SemverCompat::parse(&plan.version);
    let floor = crate::parse::SemverCompat::parse(crate::build_info::control_broker_floor());
    if !installed.comparable || !floor.comparable || installed.cmp_triple(&floor) == Ordering::Less
    {
        return Ok(LegacyControlBrokerRecovery::NotNeeded);
    }
    let Some(bin) = plan.self_path.parent() else {
        return Ok(LegacyControlBrokerRecovery::NotNeeded);
    };
    if !bin.ends_with("bin")
        || !bin.parent().is_some_and(|root| {
            crate::control_broker_service::is_default_root(
                root,
                home,
                home.canonicalize().ok().as_deref(),
            )
        })
    {
        return Ok(LegacyControlBrokerRecovery::NotNeeded);
    }
    if bin.join(control_broker_basename()).is_file() {
        return Ok(LegacyControlBrokerRecovery::NotNeeded);
    }

    let state_dir = home.join(".pulp").join("state");
    let marker = state_dir.join("control-broker-legacy-transition.marker");
    let marker_key = format!(
        "schema=1\nrelease_version={}\ninstall_root={}\n",
        plan.version,
        home.join(".pulp").display()
    );
    if let Ok(contents) = fs::read_to_string(&marker) {
        if contents.starts_with(&marker_key) {
            return Ok(LegacyControlBrokerRecovery::AlreadyAttempted {
                succeeded: contents.contains("outcome=success\n"),
            });
        }
    }
    fs::create_dir_all(&state_dir).map_err(|e| {
        CliError::Other(format!(
            "could not create control broker state directory {}: {e}",
            state_dir.display()
        ))
    })?;
    write_private_marker(
        &marker,
        format!("{marker_key}outcome=failure\nerror_code=transition_interrupted\n").as_bytes(),
    )?;

    let archive = fetch()?;
    let installed = install(plan, &archive)?;
    if installed == ControlBrokerInstall::NotPresent {
        return Err(CliError::Other(format!(
            "release {} does not contain the expected Darwin control broker",
            plan.version
        )));
    }
    write_private_marker(
        &marker,
        format!("{marker_key}outcome=success\nerror_code=none\n").as_bytes(),
    )?;
    Ok(LegacyControlBrokerRecovery::Recovered)
}

fn write_private_marker(path: &Path, contents: &[u8]) -> Result<()> {
    let temporary = path.with_extension("marker.new");
    fs::write(&temporary, contents).map_err(|e| {
        CliError::Other(format!(
            "could not write control broker marker {}: {e}",
            temporary.display()
        ))
    })?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(&temporary, fs::Permissions::from_mode(0o600)).map_err(|e| {
            CliError::Other(format!(
                "could not secure control broker marker {}: {e}",
                temporary.display()
            ))
        })?;
    }
    fs::rename(&temporary, path).map_err(|e| {
        CliError::Other(format!(
            "could not publish control broker marker {}: {e}",
            path.display()
        ))
    })
}

/// Install the optional control broker and commit it only after `reconcile`
/// proves the per-user health-only service is usable.
///
/// The callback owns plist/launchd reconciliation. If it fails, this function
/// restores the exact previous broker binary (or removes a newly-created one)
/// before returning the error. Non-macOS targets ignore the Darwin-only
/// payload defensively.
///
/// # Errors
///
/// Returns filesystem errors from staging or rollback, or the callback error.
pub fn install_control_broker_with(
    plan: &InstallPlan,
    archive: &ExtractedArchive,
    reconcile: impl FnOnce(&Path, &mut dyn FnMut() -> Result<()>) -> Result<()>,
) -> Result<ControlBrokerInstall> {
    let Some(src) = archive.new_control_broker.as_deref() else {
        return Ok(ControlBrokerInstall::NotPresent);
    };
    let companions = match (
        archive.new_control_standalone_host.as_deref(),
        archive.new_control_standalone_manifest.as_deref(),
        archive.new_control_standalone_runtime.as_deref(),
    ) {
        (Some(host), Some(manifest), Some(runtime)) => Some((host, manifest, runtime)),
        (None, None, None) => None,
        _ => {
            return Err(CliError::Other(
                "control broker install requires the complete Standalone runtime closure"
                    .to_owned(),
            ));
        }
    };
    install_control_broker_path_with_optional_companions(plan, src, companions, reconcile)
}

/// Path-based form used by the fresh installer after it stages the broker
/// separately from the rest of the release archive.
///
/// # Errors
///
/// Returns filesystem errors from staging or rollback, or the callback error.
pub fn install_control_broker_path_with(
    plan: &InstallPlan,
    src: &Path,
    standalone_host: &Path,
    standalone_manifest: &Path,
    standalone_runtime: &Path,
    reconcile: impl FnOnce(&Path, &mut dyn FnMut() -> Result<()>) -> Result<()>,
) -> Result<ControlBrokerInstall> {
    install_control_broker_path_with_optional_companions(
        plan,
        src,
        Some((standalone_host, standalone_manifest, standalone_runtime)),
        reconcile,
    )
}

fn install_control_broker_path_with_optional_companions(
    plan: &InstallPlan,
    src: &Path,
    companions: Option<(&Path, &Path, &Path)>,
    reconcile: impl FnOnce(&Path, &mut dyn FnMut() -> Result<()>) -> Result<()>,
) -> Result<ControlBrokerInstall> {
    install_control_broker_path_with_version_probe(
        plan,
        src,
        companions,
        reconcile,
        |candidate| {
            crate::control_broker_service::control_broker_payload_release_version(
                candidate,
                std::time::Duration::from_secs(5),
            )
            .map_err(|error| {
                CliError::Other(format!(
                    "could not verify staged control broker release [{}]: {error}",
                    error.code()
                ))
            })
        },
        |installed| {
            crate::control_broker_service::installed_control_broker_release_version(
                installed,
                std::time::Duration::from_secs(5),
            )
            .map_err(|error| {
                CliError::Other(format!(
                    "could not verify installed control broker release [{}]: {error}",
                    error.code()
                ))
            })
        },
    )
}

fn control_companions<'a>(
    host: &'a Path,
    manifest: &'a Path,
    runtime: &'a Path,
) -> [(&'a Path, &'static str, &'static str, u32); 3] {
    [
        (
            host,
            control_standalone_host_basename(),
            "Standalone host",
            0o700,
        ),
        (
            manifest,
            control_standalone_manifest_basename(),
            "Standalone capability manifest",
            0o600,
        ),
        (
            runtime,
            control_standalone_runtime_basename(),
            "Standalone runtime library",
            0o700,
        ),
    ]
}

fn install_control_broker_path_with_version_probe(
    plan: &InstallPlan,
    src: &Path,
    companions: Option<(&Path, &Path, &Path)>,
    reconcile: impl FnOnce(&Path, &mut dyn FnMut() -> Result<()>) -> Result<()>,
    inspect_candidate_version: impl FnOnce(&Path) -> Result<Option<String>>,
    inspect_installed_version: impl FnOnce(&Path) -> Result<Option<String>>,
) -> Result<ControlBrokerInstall> {
    if !cfg!(target_os = "macos") {
        return Ok(ControlBrokerInstall::NotPresent);
    }
    let (dst, existed, backup) = control_broker_install_paths(plan, src)?;
    let install_dir = dst.parent().expect("broker destination has parent");
    let companion_paths = companions
        .map(|(host_src, manifest_src, runtime_src)| {
            let mut paths = Vec::new();
            for (source, basename, label, mode) in
                control_companions(host_src, manifest_src, runtime_src)
            {
                let destination = install_dir.join(basename);
                validate_regular_install_file(source, label)?;
                validate_nonsymlink_destination(&destination, label)?;
                paths.push(CompanionPath {
                    source: source.to_owned(),
                    existed: destination.exists(),
                    backup: backup_path(&destination),
                    destination,
                    mode,
                });
            }
            Ok::<_, CliError>(paths)
        })
        .transpose()?;
    let _install_lock = ControlBrokerInstallerLock::acquire(&dst)?;
    let candidate_version = inspect_candidate_version(src)?.ok_or_else(|| {
        CliError::Other("staged control broker did not report a release version".to_owned())
    })?;
    if candidate_version != plan.version {
        return Err(CliError::Other(format!(
            "staged control broker release {candidate_version} does not match installer plan {}",
            plan.version
        )));
    }
    let candidate = crate::parse::SemverCompat::parse(&candidate_version);
    let standalone_floor =
        crate::parse::SemverCompat::parse(crate::build_info::control_standalone_host_floor());
    if !candidate.comparable || !standalone_floor.comparable {
        return Err(CliError::Other(
            "could not compare staged control broker release with Standalone host floor".to_owned(),
        ));
    }
    if candidate.cmp_triple(&standalone_floor) != std::cmp::Ordering::Less && companions.is_none() {
        return Err(CliError::Other(format!(
            "control broker release {candidate_version} requires the complete Standalone runtime closure"
        )));
    }
    let installed_version = if existed {
        inspect_installed_version(&dst)?
    } else {
        None
    };
    refuse_downgrade(&candidate_version, installed_version.as_deref())?;
    if backup.exists() {
        fs::remove_file(&backup).map_err(|e| {
            CliError::Other(format!(
                "could not remove stale broker backup {}: {e}",
                backup.display()
            ))
        })?;
    }
    if let Some(paths) = &companion_paths {
        for path in paths {
            if path.backup.exists() {
                fs::remove_file(&path.backup).map_err(|e| {
                    CliError::Other(format!(
                        "could not remove stale control companion backup {}: {e}",
                        path.backup.display()
                    ))
                })?;
            }
        }
    }
    if existed {
        fs::rename(&dst, &backup).map_err(|e| {
            CliError::Other(format!(
                "could not move control broker {} aside: {e}",
                dst.display()
            ))
        })?;
    }
    if let Some(paths) = &companion_paths {
        for (index, path) in paths.iter().enumerate() {
            if path.existed {
                if let Err(e) = fs::rename(&path.destination, &path.backup) {
                    for retained in paths[..index].iter().rev() {
                        if retained.existed {
                            let _ = fs::rename(&retained.backup, &retained.destination);
                        }
                    }
                    if existed {
                        let _ = fs::rename(&backup, &dst);
                    }
                    return Err(CliError::Other(format!(
                        "could not retain control companion {}: {e}",
                        path.destination.display()
                    )));
                }
            }
        }
    }
    if let Err(error) = copy_with_exec(src, &dst) {
        if existed {
            let _ = fs::rename(&backup, &dst);
        }
        restore_companions(&companion_paths);
        return Err(error);
    }
    if let Some(paths) = &companion_paths {
        for path in paths {
            if let Err(error) = copy_with_mode(&path.source, &path.destination, path.mode) {
                let _ = fs::remove_file(&dst);
                if existed {
                    let _ = fs::rename(&backup, &dst);
                }
                restore_companions(&companion_paths);
                return Err(error);
            }
        }
    }

    let rolled_back = std::cell::Cell::new(false);
    let mut rollback_binary = || {
        if rolled_back.get() {
            return Ok(());
        }
        if dst.exists() {
            fs::remove_file(&dst).map_err(|rollback_error| {
                CliError::Other(format!(
                    "could not remove replacement control broker {}: {rollback_error}",
                    dst.display()
                ))
            })?;
        }
        if existed {
            fs::rename(&backup, &dst).map_err(|rollback_error| {
                CliError::Other(format!(
                    "could not restore retained control broker {}: {rollback_error}",
                    dst.display()
                ))
            })?;
        }
        restore_companions(&companion_paths);
        rolled_back.set(true);
        Ok(())
    };

    if let Err(error) = reconcile(&dst, &mut rollback_binary) {
        if let Err(rollback_error) = rollback_binary() {
            return Err(CliError::Other(format!(
                "control broker activation failed ({error}); rollback of {} also failed: {rollback_error}",
                dst.display()
            )));
        }
        return Err(error);
    }
    if rolled_back.get() {
        return Err(CliError::Other(
            "control broker reconciliation reported success after rolling back the binary"
                .to_owned(),
        ));
    }

    if existed {
        fs::remove_file(&backup).map_err(|e| {
            CliError::Other(format!(
                "control broker activated but backup cleanup failed at {}: {e}",
                backup.display()
            ))
        })?;
        cleanup_companion_backups(&companion_paths)?;
        Ok(ControlBrokerInstall::Replaced)
    } else {
        cleanup_companion_backups(&companion_paths)?;
        Ok(ControlBrokerInstall::Created)
    }
}

struct CompanionPath {
    source: PathBuf,
    destination: PathBuf,
    existed: bool,
    backup: PathBuf,
    mode: u32,
}

type CompanionPaths = Option<Vec<CompanionPath>>;

fn restore_companions(paths: &CompanionPaths) {
    if let Some(paths) = paths {
        for path in paths.iter().rev() {
            let _ = fs::remove_file(&path.destination);
            if path.existed {
                let _ = fs::rename(&path.backup, &path.destination);
            }
        }
    }
}

fn cleanup_companion_backups(paths: &CompanionPaths) -> Result<()> {
    if let Some(paths) = paths {
        for path in paths {
            if path.existed {
                fs::remove_file(&path.backup).map_err(|e| {
                    CliError::Other(format!(
                        "control companion activated but backup cleanup failed at {}: {e}",
                        path.backup.display()
                    ))
                })?;
            }
        }
    }
    Ok(())
}

fn validate_regular_install_file(path: &Path, label: &str) -> Result<()> {
    let metadata = fs::symlink_metadata(path).map_err(|e| {
        CliError::Other(format!(
            "could not inspect staged {label} {}: {e}",
            path.display()
        ))
    })?;
    if metadata.file_type().is_symlink() || !metadata.is_file() {
        return Err(CliError::Other(format!(
            "staged {label} must be a regular file: {}",
            path.display()
        )));
    }
    Ok(())
}

fn validate_nonsymlink_destination(path: &Path, label: &str) -> Result<()> {
    if fs::symlink_metadata(path).is_ok_and(|metadata| metadata.file_type().is_symlink()) {
        return Err(CliError::Other(format!(
            "refusing to replace symlinked {label} destination {}",
            path.display()
        )));
    }
    Ok(())
}

fn copy_with_mode(src: &Path, dst: &Path, mode: u32) -> Result<()> {
    fs::copy(src, dst).map_err(|e| {
        CliError::Other(format!(
            "could not copy {} to {}: {e}",
            src.display(),
            dst.display()
        ))
    })?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        fs::set_permissions(dst, fs::Permissions::from_mode(mode))
            .map_err(|e| CliError::Other(format!("could not chmod {}: {e}", dst.display())))?;
    }
    Ok(())
}

fn control_broker_install_paths(
    plan: &InstallPlan,
    src: &Path,
) -> Result<(PathBuf, bool, PathBuf)> {
    let source_metadata = fs::symlink_metadata(src).map_err(|e| {
        CliError::Other(format!(
            "could not inspect staged control broker {}: {e}",
            src.display()
        ))
    })?;
    if source_metadata.file_type().is_symlink() || !source_metadata.is_file() {
        return Err(CliError::Other(format!(
            "staged control broker must be a regular file: {}",
            src.display()
        )));
    }
    let install_dir = plan.self_path.parent().ok_or_else(|| {
        CliError::Other(format!(
            "could not resolve install directory for {}",
            plan.self_path.display()
        ))
    })?;
    let dst = install_dir.join(control_broker_basename());
    if fs::symlink_metadata(&dst).is_ok_and(|metadata| metadata.file_type().is_symlink()) {
        return Err(CliError::Other(format!(
            "refusing to replace symlinked control broker destination {}",
            dst.display()
        )));
    }
    let existed = dst.exists();
    let backup = backup_path(&dst);
    Ok((dst, existed, backup))
}

/// Summary of which binaries were touched. Surfaced to the user so
/// they can see the release-binary install ran cleanly.
#[derive(Debug, Clone, Copy)]
pub struct InstallReport {
    /// `true` whenever the running `pulp` was replaced (always for a
    /// successful install — kept as a field for symmetry).
    pub pulp_replaced: bool,
    /// Sibling `pulp-cpp` was overwritten in place.
    pub cpp_replaced: bool,
    /// Sibling `pulp-cpp` did not exist before this install and was
    /// freshly dropped from the archive (pre-swap → post-swap
    /// transition).
    pub cpp_created: bool,
    /// Sibling `pulp-mcp` was overwritten in place.
    pub mcp_replaced: bool,
    /// Sibling `pulp-mcp` did not exist before this install and was
    /// freshly dropped from the archive.
    pub mcp_created: bool,
}

/// Heavy live path: download the tarball, extract it into `tmp_dir`,
/// and locate the binaries.
///
/// Shells out to `curl` + `tar` to avoid pulling in tar / flate2 deps.
/// Both are present on every supported platform: macOS / Linux ship
/// them, Windows 10+ ships `tar` (bsdtar) and `curl` in
/// `C:\Windows\System32`.
///
/// # Errors
///
/// [`CliError::Other`] for filesystem, curl, or tar failures. Network
/// failures surface as a non-zero curl exit.
pub fn fetch_and_extract(plan: &InstallPlan, tmp_dir: &Path) -> Result<ExtractedArchive> {
    fs::create_dir_all(tmp_dir).map_err(|e| {
        CliError::Other(format!(
            "could not create download dir {}: {e}",
            tmp_dir.display()
        ))
    })?;
    let asset_path = tmp_dir.join(&plan.asset);
    let asset_str = asset_path
        .to_str()
        .ok_or_else(|| CliError::Other(format!("non-UTF8 path {}", asset_path.display())))?;
    let dl = Command::new("curl")
        .args([
            "-fSL",
            "--connect-timeout",
            "5",
            "--max-time",
            "300",
            "-o",
            asset_str,
            &plan.url,
        ])
        .status()
        .map_err(|e| CliError::Other(format!("could not spawn curl: {e}")))?;
    if !dl.success() {
        return Err(CliError::Other(format!(
            "download failed for {}: curl exit {:?}",
            plan.url,
            dl.code()
        )));
    }
    let manifest = fetch_manifest(
        &release_asset_url(&plan.version, MANIFEST_ASSET_NAME),
        &tmp_dir.join(MANIFEST_ASSET_NAME),
    );
    match verify_release_archive(
        &asset_path,
        &plan.asset,
        &plan.version,
        &checksum_manifest_floor()?,
        manifest.as_deref(),
    )? {
        ArchiveVerification::Verified(digest) => println!("  Verified SHA-256: {digest}"),
        ArchiveVerification::UnverifiedLegacy(why) => eprintln!("WARNING: {why}"),
    }
    extract_archive(&asset_path, tmp_dir, plan.is_zip)?;
    locate_binaries_in_archive(tmp_dir)
}

/// The `tar` to unpack with. Git Bash puts GNU tar first on `PATH`, and GNU tar
/// reads `C:\x.tar.gz` as a file on a remote host named C, so Windows uses its
/// own `System32\tar.exe` when it is there.
fn tar_program() -> PathBuf {
    if cfg!(windows) {
        if let Some(root) = std::env::var_os("SystemRoot") {
            return windows_tar_program(Path::new(&root));
        }
    }
    PathBuf::from("tar")
}

fn windows_tar_program(system_root: &Path) -> PathBuf {
    let candidate = system_root.join("System32").join("tar.exe");
    if candidate.is_file() {
        candidate
    } else {
        PathBuf::from("tar")
    }
}

fn extract_archive(archive: &Path, dst: &Path, is_zip: bool) -> Result<()> {
    let archive_str = archive
        .to_str()
        .ok_or_else(|| CliError::Other(format!("non-UTF8 archive path {}", archive.display())))?;
    let dst_str = dst
        .to_str()
        .ok_or_else(|| CliError::Other(format!("non-UTF8 dst path {}", dst.display())))?;
    // Windows' bsdtar handles ZIP via `tar -xf`; tar.gz uses `-xzf`.
    let flags = if is_zip { "-xf" } else { "-xzf" };
    let s = Command::new(tar_program())
        .args([flags, archive_str, "-C", dst_str])
        .status()
        .map_err(|e| CliError::Other(format!("could not spawn tar: {e}")))?;
    if !s.success() {
        return Err(CliError::Other(format!(
            "tar {flags} {} failed (exit {:?})",
            archive.display(),
            s.code()
        )));
    }
    Ok(())
}

#[cfg(test)]
#[path = "install/tests.rs"]
mod tests;
