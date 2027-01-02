//! Validate the incoming release before touching the install transaction.
//! Only the paths in the private extraction can satisfy this check.

use crate::install::{
    cpp_basename, mcp_basename, private_temp_dir, pulp_basename, version_at_or_above,
    ExtractedArchive,
};
use crate::{CliError, Result};
use command_group::CommandGroup;
use std::fs;
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

/// Never remove an input directory supplied by a caller.
pub(super) struct Scratch(PathBuf);

impl Scratch {
    pub(super) fn new() -> Result<Self> {
        private_temp_dir("pulp-upgrade").map(Self)
    }

    pub(super) fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn probe(tool: &Path, flag: &str, home: &Path, timeout: Duration) -> io::Result<String> {
    let mut child = Command::new(tool)
        .arg(flag)
        .current_dir(home)
        .env("HOME", home)
        .env("PULP_HOME", home)
        .env("PULP_UPDATE_CHECK_DISABLED", "1")
        .env("PULP_NO_UPDATE_CHECK", "1")
        .env_remove("PULP_USE_CPP")
        .env_remove("PULP_RS_CPP_BINARY")
        .env_remove("PULP_RS_CLI_VERSION")
        .env_remove("PULP_UPGRADE_INSTALL_TARBALL_DIR")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .group_spawn()?;

    // Read and wait together. A hung tool, excess output, or a child
    // retaining the pipe must not strand a manual upgrade.
    let mut read = || {
        let stdout = child
            .inner()
            .stdout
            .take()
            .ok_or_else(|| io::Error::other("no stdout"))?;
        let reader = std::thread::Builder::new().spawn(move || {
            let mut data = String::new();
            stdout.take(4097).read_to_string(&mut data)?;
            if data.len() > 4096 {
                return Err(io::Error::other("version output too long"));
            }
            Ok(data)
        })?;
        // Drain even a noisy loader. Retain only a bounded single-line
        // diagnostic so that a failed probe can name a missing library.
        let mut errors = child
            .inner()
            .stderr
            .take()
            .ok_or_else(|| io::Error::other("no stderr"))?;
        // Publish the prefix as it arrives. A helper can inherit stderr
        // and keep the pipe open after the actual tool has exited.
        let (send, received) = std::sync::mpsc::channel();
        let detail = std::thread::Builder::new().spawn(move || {
            let mut buf = [0; 1200];
            let mut left = buf.len();
            while left > 0 {
                let n = errors.read(&mut buf[..left])?;
                if n == 0 {
                    return Ok::<_, io::Error>(());
                }
                let _ = send.send(buf[..n].to_vec());
                left -= n;
            }
            io::copy(&mut errors, &mut io::sink()).map(drop)
        })?;
        let start = Instant::now();
        loop {
            let expired = start.elapsed() >= timeout;
            if let Some(status) = child.inner().try_wait()? {
                if !status.success() && (detail.is_finished() || expired) {
                    let prefix = received.try_iter().flatten().collect::<Vec<_>>();
                    let message = String::from_utf8_lossy(&prefix)
                        .chars()
                        .take(300)
                        .map(|c| if c.is_control() { ' ' } else { c })
                        .collect::<String>();
                    return Err(io::Error::other(format!(
                        "version query exited with {status} {message}"
                    )));
                }
                if status.success() && reader.is_finished() && detail.is_finished() {
                    return reader
                        .join()
                        .map_err(|_| io::Error::other("version reader stopped"))?;
                }
            }
            if expired {
                break;
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        Err(io::Error::new(
            io::ErrorKind::TimedOut,
            "version query timed out",
        ))
    };
    read().map_err(|error| {
        let _ = child.kill();
        let _ = child.wait();
        error
    })
}

pub(super) fn installed_version(path: &Path) -> Result<String> {
    let metadata = fs::symlink_metadata(path).map_err(|e| CliError::io(path, e))?;
    if !metadata.is_file() {
        return Err(CliError::Other(format!(
            "Unsafe tool destination {}. Move the conflicting entry aside and retry.",
            path.display()
        )));
    }

    let scratch = Scratch::new()?;
    let home = std::path::absolute(scratch.path()).map_err(|e| CliError::io(scratch.path(), e))?;
    probe(path, "--version", &home, Duration::from_secs(30))
        .map(|reply| reply.lines().next().unwrap_or_default().to_owned())
        .map_err(|e| CliError::Other(format!("cannot read destination launcher version: {e}. Choose an explicit release with `pulp upgrade --install --to X.Y.Z`.")))
}

pub(super) fn check(archive: &ExtractedArchive, version: &str) -> Result<()> {
    let reject = |tool: &str, why: &str| {
        CliError::Other(format!(
            "Incomplete Pulp CLI release v{version}: {tool} {why}. No tools were replaced. \
             Retry with a complete release for this platform."
        ))
    };
    // PULP_HOME can be relative. The probes run outside the caller's
    // project, so resolve their private home before changing directories.
    let scratch = Scratch::new()?;
    let home = std::path::absolute(scratch.path()).map_err(|e| CliError::io(scratch.path(), e))?;
    let checks = [
        (
            pulp_basename(),
            Some(&archive.new_pulp),
            "--version",
            String::from(version),
        ),
        (
            cpp_basename(),
            archive.new_cpp.as_ref(),
            "version",
            format!("Pulp SDK version: {version}"),
        ),
        (
            mcp_basename(),
            archive.new_mcp.as_ref(),
            "--version",
            format!("pulp-mcp {version}"),
        ),
    ];
    for (name, source, flag, expected) in checks {
        // The engine and server first shipped in different releases.
        // A malformed version never opts into a legacy layout. Check any
        // optional tool present in the archive before installing it too.
        if source.is_none()
            && ((name == cpp_basename() && !version_at_or_above(version, "0.78.0"))
                || (name == mcp_basename() && !version_at_or_above(version, "0.102.0")))
        {
            continue;
        }
        let source = source.ok_or_else(|| reject(name, "is missing"))?;
        let file = fs::symlink_metadata(source).map_err(|e| reject(name, &e.to_string()))?;
        if !file.is_file() || file.len() == 0 {
            return Err(reject(name, "must be a nonempty regular file"));
        }
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            if file.permissions().mode() & 0o111 == 0 {
                return Err(reject(name, "is not executable"));
            }
        }
        // The Rust launcher first supported --version in 1.310.0.
        if name == pulp_basename() && !version_at_or_above(version, "1.310.0") {
            continue;
        }
        let path = std::path::absolute(source).map_err(|e| reject(name, &e.to_string()))?;
        let reply = probe(&path, flag, &home, Duration::from_secs(30))
            .map_err(|e| reject(name, &e.to_string()))?;
        if reply.lines().next() != Some(expected.as_str()) {
            return Err(reject(name, "did not report the requested version"));
        }
    }
    Ok(())
}

#[cfg(all(test, unix))]
#[test]
fn a_helper_holding_stderr_does_not_hide_the_loader_exit() {
    let dir = tempfile::tempdir().unwrap();
    let script = dir.path().join("probe");
    fs::write(
        &script,
        "echo missing-library >&2\n/bin/sleep 10 >/dev/null &\nexit 127\n",
    )
    .unwrap();
    let start = Instant::now();
    let err = probe(
        Path::new("/bin/sh"),
        "probe",
        dir.path(),
        Duration::from_secs(1),
    )
    .unwrap_err();
    assert_ne!(err.kind(), io::ErrorKind::TimedOut);
    assert!(
        err.to_string().contains("127") && err.to_string().contains("missing-library"),
        "{err}"
    );
    assert!(start.elapsed() < Duration::from_secs(6));
}

#[cfg(all(test, unix))]
#[test]
fn a_stalled_version_query_is_bounded() {
    let dir = tempfile::tempdir().unwrap();
    let err = probe(
        Path::new("/bin/sleep"),
        "5",
        dir.path(),
        Duration::from_millis(100),
    )
    .unwrap_err();
    assert_eq!(err.kind(), io::ErrorKind::TimedOut);
}
