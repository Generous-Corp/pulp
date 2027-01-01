//! Run a copied launcher against private, already-extracted release fixtures.
//! The explicit target bypasses discovery. No downloads, service, or user install.
#![cfg(unix)]

use std::fs;
use std::os::unix::fs::{symlink, MetadataExt, PermissionsExt};
use std::path::Path;
use std::process::Command;

const TOOLS: [&str; 3] = ["pulp", "pulp-cpp", "pulp-mcp"];

fn script(path: &Path, body: &str) {
    fs::write(path, format!("#!/bin/sh\nset -eu\n{body}\n")).unwrap();
    fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
}

fn identities(bin: &Path) -> Vec<(u64, Vec<u8>)> {
    TOOLS
        .iter()
        .map(|name| {
            let path = bin.join(name);
            let file = if path.is_dir() {
                path.join("user-data")
            } else {
                path.clone()
            };
            (fs::metadata(&path).unwrap().ino(), fs::read(file).unwrap())
        })
        .collect()
}

fn exercise(version: &str, fault: &str) {
    let home = tempfile::tempdir().unwrap();
    let root = home.path();
    let active = root.join("installed tools");
    let incoming = root.join("incoming tools");
    fs::create_dir(&active).unwrap();
    fs::create_dir(&incoming).unwrap();
    let launcher = active.join("pulp");
    fs::copy(env!("CARGO_BIN_EXE_pulp"), &launcher).unwrap();
    for name in &TOOLS[1..] {
        script(&active.join(name), "exit 21");
    }
    let alias_dir = root.join("links");
    let alias = alias_dir.join("pulp");
    let via_link = fault.starts_with("alias");
    if via_link {
        fs::create_dir(&alias_dir).unwrap();
        symlink(&launcher, &alias).unwrap();
        for name in &TOOLS[1..] {
            fs::write(alias_dir.join(name), b"neighbor").unwrap();
        }
    }
    if fault == "directory" {
        let dir = active.join("pulp-mcp");
        fs::remove_file(&dir).unwrap();
        fs::create_dir(&dir).unwrap();
        fs::write(dir.join("user-data"), b"keep").unwrap();
    }
    let before = identities(&active);
    let check = r#"test -z "${PULP_RS_CLI_VERSION:-}${PULP_RS_CPP_BINARY:-}"
test "$PULP_UPDATE_CHECK_DISABLED" = 1
test ! -e "$PULP_HOME/pending-upgrade"
if read -r _; then exit 57; fi"#;
    for (name, arg, prefix) in [
        ("pulp", "--version", ""),
        ("pulp-cpp", "version", "Pulp SDK version: "),
        ("pulp-mcp", "--version", "pulp-mcp "),
    ] {
        let path = incoming.join(name);
        let reply = format!("{check}\ntest \"$*\" = {arg}\necho '{prefix}{version}'");
        script(&path, &reply);
    }
    let cpp = incoming.join("pulp-cpp");
    let server = incoming.join("pulp-mcp");
    match fault {
        "mixed" | "alias-mixed" => script(&cpp, "echo 'Pulp SDK version: 1.329.0'"),
        "loader" => script(
            &cpp,
            r"printf 'missing libexample.so\n\033[31m%09000d' 0 >&2; exit 127",
        ),
        "wrong-launcher" => script(&incoming.join("pulp"), "echo 1.329.0"),
        "wrong-server" => script(&server, "echo 'pulp-mcp 1.329.0'"),
        "empty" => fs::write(&server, "").unwrap(),
        "missing" => fs::remove_file(&cpp).unwrap(),
        "missing-mcp" => fs::remove_file(&server).unwrap(),
        "not-executable" => fs::set_permissions(&cpp, fs::Permissions::from_mode(0o600)).unwrap(),
        "link" => {
            fs::rename(&cpp, root.join("alternate")).unwrap();
            symlink(root.join("alternate"), &cpp).unwrap();
        }
        "nonzero" => script(&server, &format!("echo 'pulp-mcp {version}'\nexit 5")),
        "oversize" => script(
            &cpp,
            &format!("echo 'Pulp SDK version: {version}'\nprintf '%05000d' 1"),
        ),
        "before-version-flag" => script(&incoming.join("pulp"), "exit 42"),
        "dual" | "dual-missing" | "dual-mixed" => {
            fs::remove_file(&server).unwrap();
            script(&incoming.join("pulp"), "exit 42");
            match fault {
                "dual-missing" => fs::remove_file(&cpp).unwrap(),
                "dual-mixed" => script(&cpp, "echo 'Pulp SDK version: 0.77.0'"),
                _ => {}
            }
        }
        "legacy" => {
            fs::remove_file(&server).unwrap();
            fs::remove_file(&cpp).unwrap();
            script(&incoming.join("pulp"), "exit 42");
        }
        "complete" | "alias" | "directory" => {}
        _ => unreachable!(),
    }
    let marker = root.join("pending-upgrade");
    fs::write(&marker, "sentinel").unwrap();
    let input = root.join("input");
    fs::write(&input, b"a probe must not consume launcher input\n").unwrap();
    let output = Command::new(if via_link { &alias } else { &launcher })
        .stdin(fs::File::open(input).unwrap())
        .env_clear()
        .env("PATH", &active)
        .env("HOME", root)
        .env("PULP_HOME", root)
        .env("PULP_NO_UPDATE_CHECK", "1")
        .env("PULP_AUDIO_DEVICE", "null")
        .env("PULP_RS_CLI_VERSION", "1.200.0")
        .env("PULP_RS_CPP_BINARY", active.join("pulp-cpp"))
        .env("PULP_UPGRADE_INSTALL_TARBALL_DIR", &incoming)
        .current_dir(root)
        .args(["upgrade", "--install", "--to", version])
        .output()
        .unwrap();
    let err = String::from_utf8_lossy(&output.stderr);
    let out = String::from_utf8_lossy(&output.stdout);
    if via_link {
        assert_eq!(fs::read_link(&alias).unwrap(), launcher);
        for name in &TOOLS[1..] {
            assert_eq!(fs::read(alias_dir.join(name)).unwrap(), b"neighbor");
        }
    }
    if fault == "loader" {
        assert!(
            err.contains("127") && err.contains("missing libexample.so"),
            "{err}"
        );
        assert!(!err.contains('\u{1b}') && err.len() < 600, "{err}");
    }
    if fault == "directory" {
        assert!(active.join("pulp-mcp").is_dir());
        assert!(err.contains("Unsafe tool destination"), "{err}");
    }
    let good = matches!(
        fault,
        "complete" | "alias" | "before-version-flag" | "legacy" | "dual"
    );
    assert_eq!(
        output.status.code(),
        Some(i32::from(!good)),
        "{fault}: {err} {out}"
    );
    assert_eq!(out.contains("Pulp CLI upgraded"), good, "{fault}: {out}");
    if good {
        for (index, name) in TOOLS.iter().enumerate() {
            if incoming.join(name).exists() {
                assert_eq!(
                    fs::read(active.join(name)).unwrap(),
                    fs::read(incoming.join(name)).unwrap()
                );
            } else {
                assert_eq!(identities(&active)[index], before[index]);
                assert!(!out.contains(name), "{fault}: {out}");
            }
        }
    } else {
        assert!(err.contains("No tools were replaced"), "{fault}: {err}");
        assert_eq!(identities(&active), before, "{fault}");
    }
    assert_eq!(fs::read_to_string(marker).unwrap(), "sentinel");
    assert!(incoming.is_dir());
    if let Ok(temp) = fs::read_dir(root.join("tmp")) {
        assert!(temp.into_iter().all(|entry| !entry
            .unwrap()
            .file_name()
            .to_string_lossy()
            .starts_with("pulp-upgrade-")));
    }
}

#[test]
fn accepts_complete_payload_and_pinned_older_layouts() {
    exercise("1.330.0", "complete");
    exercise("1.309.0", "before-version-flag");
    exercise("0.102.0", "before-version-flag");
    exercise("0.101.0", "dual");
    exercise("0.78.0", "dual");
    exercise("0.77.0", "legacy");
}

#[test]
fn rejects_a_missing_or_stale_engine_in_dual_releases() {
    for version in ["0.78.0", "0.101.0"] {
        for fault in ["dual-missing", "dual-mixed"] {
            exercise(version, fault);
        }
    }
}

#[test]
fn requires_mcp_from_its_first_release() {
    exercise("0.102.0", "missing-mcp");
}

#[test]
fn verifies_unexpected_companions_in_an_old_archive() {
    exercise("0.77.0", "complete");
    exercise("0.77.0", "mixed");
    exercise("0.77.0", "wrong-server");
    exercise("0.101.0", "wrong-server");
}

// macOS may report a launcher symlink from current_exe(). The private cache
// pipe gives the test a deterministic point inside release discovery.
#[cfg(target_os = "macos")]
#[test]
fn changing_a_launcher_link_during_discovery_cannot_change_the_target() {
    use std::os::unix::fs::OpenOptionsExt;
    use std::time::{Duration, Instant};
    let dir = tempfile::tempdir().unwrap();
    let root = dir.path();
    let active = root.join("active");
    let other = root.join("other");
    let archive = root.join("incoming");
    for folder in [&active, &other, &archive] {
        fs::create_dir(folder).unwrap();
    }
    fs::copy(env!("CARGO_BIN_EXE_pulp"), active.join("pulp")).unwrap();
    for name in TOOLS {
        fs::write(other.join(name), b"untouched").unwrap();
    }
    let before = identities(&other);
    let link = root.join("launcher");
    symlink(active.join("pulp"), &link).unwrap();
    script(&archive.join("pulp"), "echo 1.331.0");
    script(
        &archive.join("pulp-cpp"),
        "echo 'Pulp SDK version: 1.331.0'",
    );
    script(&archive.join("pulp-mcp"), "echo 'pulp-mcp 1.331.0'");
    let cache = root.join("update-cache.json");
    assert!(Command::new("/usr/bin/mkfifo")
        .arg(&cache)
        .status()
        .unwrap()
        .success());
    let mut child = Command::new(&link)
        .env_clear()
        .env("PATH", "/bin:/usr/bin")
        .env("HOME", root)
        .env("PULP_HOME", root)
        .env("PULP_UPGRADE_INSTALL_TARBALL_DIR", &archive)
        .current_dir(root)
        .args(["upgrade", "--install", "--to", "1.331.0"])
        .spawn()
        .unwrap();
    let start = Instant::now();
    let writer = loop {
        match fs::OpenOptions::new()
            .write(true)
            .custom_flags(libc::O_NONBLOCK)
            .open(&cache)
        {
            Ok(file) => break file,
            Err(e)
                if e.raw_os_error() == Some(libc::ENXIO)
                    && start.elapsed() < Duration::from_secs(10) =>
            {
                assert!(
                    child.try_wait().unwrap().is_none(),
                    "launcher exited before discovery"
                );
                std::thread::sleep(Duration::from_millis(10));
            }
            Err(e) => {
                let _ = child.kill();
                let _ = child.wait();
                panic!("discovery never opened its cache: {e}");
            }
        }
    };
    fs::remove_file(&link).unwrap();
    symlink(other.join("pulp"), &link).unwrap();
    fs::remove_file(cache).unwrap();
    drop(writer);
    assert!(child.wait().unwrap().success());
    assert_eq!(identities(&other), before);
    for name in TOOLS {
        assert_eq!(
            fs::read(active.join(name)).unwrap(),
            fs::read(archive.join(name)).unwrap()
        );
    }
}

#[test]
fn launcher_link_changes_only_the_real_installation() {
    exercise("1.330.0", "alias");
    exercise("1.330.0", "alias-mixed");
}

#[test]
fn refuses_a_directory_in_a_tool_slot() {
    exercise("1.330.0", "directory");
}

#[test]
fn reports_a_bounded_loader_failure() {
    exercise("1.330.0", "loader");
}

#[test]
fn rejects_other_release_before_any_replacement() {
    for case in ["mixed", "wrong-launcher", "wrong-server"] {
        exercise("1.330.0", case);
    }
}

#[test]
fn rejects_unusable_or_missing_tools_before_any_replacement() {
    for case in [
        "missing",
        "missing-mcp",
        "empty",
        "not-executable",
        "link",
        "nonzero",
        "oversize",
    ] {
        exercise("1.330.0", case);
    }
}
