use super::*;

fn stage_control_companions(root: &Path) {
    fs::write(
        root.join(control_standalone_host_basename()),
        b"standalone-host",
    )
    .unwrap();
    fs::write(
        root.join(control_standalone_manifest_basename()),
        b"{\"schema_version\":1}",
    )
    .unwrap();
    fs::write(
        root.join(control_standalone_runtime_basename()),
        b"standalone-runtime",
    )
    .unwrap();
}

#[test]
fn control_release_payload_is_all_or_none() {
    let archive = tempfile::tempdir().unwrap();
    fs::write(archive.path().join(pulp_basename()), b"pulp").unwrap();
    fs::write(
        archive.path().join(control_standalone_host_basename()),
        b"host-without-manifest-or-broker",
    )
    .unwrap();
    let error = locate_binaries_in_archive(archive.path()).unwrap_err();
    assert!(error
        .to_string()
        .contains("must contain Standalone host, capability manifest, and runtime library"));
}

#[test]
fn historical_broker_only_payload_does_not_claim_shared_runtime_as_companion() {
    let archive = tempfile::tempdir().unwrap();
    fs::write(archive.path().join(pulp_basename()), b"pulp").unwrap();
    fs::write(archive.path().join(control_broker_basename()), b"broker").unwrap();
    fs::write(
        archive.path().join(control_standalone_runtime_basename()),
        b"shared-wgpu-runtime",
    )
    .unwrap();

    let extracted = locate_binaries_in_archive(archive.path()).unwrap();
    assert!(extracted.new_control_broker.is_some());
    assert!(extracted.new_control_standalone_host.is_none());
    assert!(extracted.new_control_standalone_manifest.is_none());
    assert!(extracted.new_control_standalone_runtime.is_none());
}

#[test]
fn upgrade_url_macos_arm64_uses_targz() {
    for version in ["0.50.0", "v0.50.0", "V0.50.0"] {
        let (asset, url) = upgrade_url_for(version, "darwin", "arm64");
        assert_eq!(asset, "pulp-darwin-arm64.tar.gz");
        assert_eq!(
            url,
            "https://github.com/Generous-Corp/pulp/releases/download/v0.50.0/pulp-darwin-arm64.tar.gz"
        );
    }
}

#[test]
fn upgrade_url_windows_x64_uses_zip() {
    let (asset, url) = upgrade_url_for("0.50.0", "windows", "x64");
    assert_eq!(asset, "pulp-windows-x64.zip");
    assert!(url.ends_with("/v0.50.0/pulp-windows-x64.zip"));
}

#[test]
fn upgrade_url_linux_x64_uses_targz() {
    let (asset, _url) = upgrade_url_for("1.2.3", "linux", "x64");
    assert_eq!(asset, "pulp-linux-x64.tar.gz");
}

const ABC_SHA256: &str = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

#[test]
fn manifest_digest_matches_the_exact_basename_only() {
    let manifest = format!(
        "{ABC_SHA256}  pulp-darwin-arm64.tar.gz\n\
         {ABC_SHA256} *pulp-linux-x64.tar.gz\r\n\
         {}  xpulp-windows-x64.zip\n",
        ABC_SHA256.to_ascii_uppercase()
    );
    assert_eq!(
        manifest_digest_for(&manifest, "pulp-darwin-arm64.tar.gz").unwrap(),
        ABC_SHA256
    );
    assert_eq!(
        manifest_digest_for(&manifest, "pulp-linux-x64.tar.gz").unwrap(),
        ABC_SHA256
    );
    let missing = manifest_digest_for(&manifest, "pulp-windows-x64.zip").unwrap_err();
    assert!(missing
        .to_string()
        .contains("no entry for pulp-windows-x64.zip"));
}

#[test]
fn manifest_digest_refuses_duplicate_and_malformed_entries() {
    let duplicate = format!("{ABC_SHA256}  a.tar.gz\n{ABC_SHA256}  a.tar.gz\n");
    assert!(manifest_digest_for(&duplicate, "a.tar.gz")
        .unwrap_err()
        .to_string()
        .contains("more than once"));
    let malformed = format!("{ABC_SHA256}  a.tar.gz\nnot-a-digest  b.tar.gz\n");
    assert!(manifest_digest_for(&malformed, "a.tar.gz")
        .unwrap_err()
        .to_string()
        .contains("malformed SHA256SUMS line 2"));
}

#[test]
fn version_floor_comparison_fails_closed() {
    assert!(version_at_or_above("0.663.1", "0.663.1"));
    assert!(version_at_or_above("0.663.1-pre", "0.663.1"));
    assert!(version_at_or_above("0.663.1-rc.1+build.7", "0.663.1"));
    assert!(version_at_or_above("1.0.0-rc1", "0.663.1"));
    assert!(version_at_or_above("v0.700.0", "0.663.1"));
    assert!(!version_at_or_above("0.663.0", "0.663.1"));
    assert!(!version_at_or_above("0.663.0-pre", "0.663.1"));
    assert!(!version_at_or_above("0.99.9", "0.663.1"));
    assert!(version_at_or_above("garbage", "0.663.1"));
}

#[test]
fn embedded_checksum_floor_is_a_semver() {
    let floor = checksum_manifest_floor().unwrap();
    assert!(semver::Version::parse(&floor).is_ok(), "{floor}");
}

#[test]
fn release_archive_verifies_against_its_manifest_entry() {
    let dir = tempfile::tempdir().unwrap();
    let archive = dir.path().join("pulp-darwin-arm64.tar.gz");
    fs::write(&archive, b"abc").unwrap();
    let manifest = format!("{ABC_SHA256}  pulp-darwin-arm64.tar.gz\n");
    let verdict = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.700.0",
        "0.663.1",
        Some(&manifest),
    )
    .unwrap();
    assert_eq!(
        verdict,
        ArchiveVerification::Verified(ABC_SHA256.to_owned())
    );
}

#[test]
fn release_archive_with_wrong_digest_is_refused() {
    let dir = tempfile::tempdir().unwrap();
    let archive = dir.path().join("pulp-darwin-arm64.tar.gz");
    fs::write(&archive, b"abd").unwrap();
    let manifest = format!("{ABC_SHA256}  pulp-darwin-arm64.tar.gz\n");
    let error = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.700.0",
        "0.663.1",
        Some(&manifest),
    )
    .unwrap_err();
    assert!(error.to_string().contains("SHA-256 mismatch"), "{error}");
    let missing = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.700.0",
        "0.663.1",
        Some("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  other.tar.gz\n"),
    )
    .unwrap_err();
    assert!(missing.to_string().contains("no entry"), "{missing}");
}

#[test]
fn missing_manifest_is_refused_at_the_floor_and_warned_below_it() {
    let dir = tempfile::tempdir().unwrap();
    let archive = dir.path().join("pulp-darwin-arm64.tar.gz");
    fs::write(&archive, b"abc").unwrap();
    let refused = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.663.1",
        "0.663.1",
        None,
    )
    .unwrap_err();
    assert!(
        refused.to_string().contains("could not fetch SHA256SUMS"),
        "{refused}"
    );
    // An exact-floor pre-release is at the floor, so its missing manifest is
    // refused too (the C++ verifier agrees).
    let prerelease = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.663.1-pre",
        "0.663.1",
        None,
    )
    .unwrap_err();
    assert!(
        prerelease
            .to_string()
            .contains("could not fetch SHA256SUMS"),
        "{prerelease}"
    );
    let legacy = verify_release_archive(
        &archive,
        "pulp-darwin-arm64.tar.gz",
        "0.600.0",
        "0.663.1",
        None,
    )
    .unwrap();
    assert!(
        matches!(legacy, ArchiveVerification::UnverifiedLegacy(ref why) if why.contains("NOT verified"))
    );
}

#[test]
fn current_platform_matches_target_os() {
    let p = current_platform();
    if cfg!(target_os = "macos") {
        assert_eq!(p, "darwin");
    } else if cfg!(target_os = "windows") {
        assert_eq!(p, "windows");
    } else {
        assert_eq!(p, "linux");
    }
}

#[test]
fn current_arch_matches_target_arch() {
    let a = current_arch();
    if cfg!(target_arch = "aarch64") {
        assert_eq!(a, "arm64");
    } else if cfg!(target_arch = "x86_64") {
        assert_eq!(a, "x64");
    } else {
        assert_eq!(a, "unknown");
    }
}

#[test]
fn pulp_basename_includes_exe_on_windows() {
    if cfg!(target_os = "windows") {
        assert_eq!(pulp_basename(), "pulp.exe");
        assert_eq!(cpp_basename(), "pulp-cpp.exe");
        assert_eq!(mcp_basename(), "pulp-mcp.exe");
        assert_eq!(import_design_basename(), "pulp-import-design.exe");
    } else {
        assert_eq!(pulp_basename(), "pulp");
        assert_eq!(cpp_basename(), "pulp-cpp");
        assert_eq!(mcp_basename(), "pulp-mcp");
        assert_eq!(import_design_basename(), "pulp-import-design");
    }
    assert_eq!(control_broker_basename(), "pulp-control-broker");
}

#[test]
fn sibling_cpp_path_is_under_self_parent() {
    let me = PathBuf::from("/opt/pulp/bin/pulp");
    let cpp = sibling_cpp_path(&me).unwrap();
    assert_eq!(cpp.parent().unwrap(), Path::new("/opt/pulp/bin"));
    assert_eq!(cpp.file_name().unwrap(), cpp_basename());
}

#[test]
fn sibling_mcp_path_is_under_self_parent() {
    let me = PathBuf::from("/opt/pulp/bin/pulp");
    let mcp = sibling_mcp_path(&me).unwrap();
    assert_eq!(mcp.parent().unwrap(), Path::new("/opt/pulp/bin"));
    assert_eq!(mcp.file_name().unwrap(), mcp_basename());
}

#[test]
fn locate_binaries_requires_pulp() {
    let td = tempfile::tempdir().unwrap();
    let err = locate_binaries_in_archive(td.path()).unwrap_err();
    assert!(err.to_string().contains("does not contain"));
}

#[test]
fn locate_binaries_finds_pulp_only() {
    let td = tempfile::tempdir().unwrap();
    let pulp = td.path().join(pulp_basename());
    fs::write(&pulp, b"new-pulp").unwrap();
    let arch = locate_binaries_in_archive(td.path()).unwrap();
    assert_eq!(arch.new_pulp, pulp);
    assert!(arch.new_cpp.is_none(), "pre-swap layout: no pulp-cpp");
    assert!(arch.new_mcp.is_none(), "pre-MCP layout: no pulp-mcp");
    assert!(arch.new_import_design.is_none());
    assert!(arch.browser_capture_runtime.is_none());
}

#[test]
fn locate_binaries_rejects_non_file_optional_sibling() {
    let td = tempfile::tempdir().unwrap();
    fs::write(td.path().join(pulp_basename()), b"pulp").unwrap();
    fs::create_dir(td.path().join(cpp_basename())).unwrap();
    let error = locate_binaries_in_archive(td.path()).unwrap_err();
    assert!(error.to_string().contains(&format!("non-file {} entry", cpp_basename())));
}

#[test]
fn locate_binaries_rejects_orphan_materialized_binding_contract() {
    let td = tempfile::tempdir().unwrap();
    fs::write(td.path().join(pulp_basename()), b"pulp").unwrap();
    let contract = td
        .path()
        .join("jsx-runtime")
        .join("materialized_binding_contract.mjs");
    fs::create_dir_all(contract.parent().unwrap()).unwrap();
    fs::write(contract, b"orphan").unwrap();
    let error = locate_binaries_in_archive(td.path()).unwrap_err();
    assert!(error
        .to_string()
        .contains("without an import-design helper/runtime pair"));
}

#[test]
fn locate_binaries_finds_pulp_cpp_mcp_and_control_broker() {
    let td = tempfile::tempdir().unwrap();
    fs::write(td.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(td.path().join(cpp_basename()), b"new-cpp").unwrap();
    fs::write(td.path().join(mcp_basename()), b"new-mcp").unwrap();
    fs::write(
        td.path().join(control_broker_basename()),
        b"new-control-broker",
    )
    .unwrap();
    stage_control_companions(td.path());
    let arch = locate_binaries_in_archive(td.path()).unwrap();
    assert!(arch.new_cpp.is_some(), "post-swap layout: pulp-cpp present");
    assert!(arch.new_mcp.is_some(), "MCP server binary present");
    assert!(
        arch.new_control_broker.is_some(),
        "Darwin control broker present"
    );
    assert!(arch.new_control_standalone_host.is_some());
    assert!(arch.new_control_standalone_manifest.is_some());
    assert!(arch.new_control_standalone_runtime.is_some());
}

#[test]
fn replace_binary_atomic_overwrites_and_cleans_backup() {
    let td = tempfile::tempdir().unwrap();
    let dst = td.path().join("pulp");
    let src = td.path().join("new");
    fs::write(&dst, b"old").unwrap();
    fs::write(&src, b"new-content").unwrap();
    replace_binary_atomic(&dst, &src).unwrap();
    assert_eq!(fs::read(&dst).unwrap(), b"new-content");
    assert!(!backup_path(&dst).exists(), "backup should be cleaned");
}

#[test]
fn replace_binary_atomic_clears_stale_backup_first() {
    let td = tempfile::tempdir().unwrap();
    let dst = td.path().join("pulp");
    let src = td.path().join("new");
    fs::write(&dst, b"old").unwrap();
    fs::write(&src, b"new-content").unwrap();
    // Plant a stale backup from a "previous failed run".
    fs::write(backup_path(&dst), b"stale").unwrap();
    replace_binary_atomic(&dst, &src).unwrap();
    assert_eq!(fs::read(&dst).unwrap(), b"new-content");
}

#[test]
fn install_new_binary_creates_new_file_with_exec_perms() {
    let td = tempfile::tempdir().unwrap();
    let dst = td.path().join("pulp-cpp");
    let src = td.path().join("new");
    fs::write(&src, b"cpp-content").unwrap();
    assert!(!dst.exists());
    install_new_binary(&dst, &src).unwrap();
    assert!(dst.exists());
    assert_eq!(fs::read(&dst).unwrap(), b"cpp-content");
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = fs::metadata(&dst).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o755, "exec perms must be set");
    }
}

#[test]
fn install_extracted_replaces_siblings_when_archive_has_them() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();

    // Existing install: all release binaries present.
    let pulp_dst = bin_dir.path().join(pulp_basename());
    let cpp_dst = bin_dir.path().join(cpp_basename());
    let mcp_dst = bin_dir.path().join(mcp_basename());
    fs::write(&pulp_dst, b"old-pulp").unwrap();
    fs::write(&cpp_dst, b"old-cpp").unwrap();
    fs::write(&mcp_dst, b"old-mcp").unwrap();

    // Archive: current release tarball.
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(arch_dir.path().join(cpp_basename()), b"new-cpp").unwrap();
    fs::write(arch_dir.path().join(mcp_basename()), b"new-mcp").unwrap();

    let plan = InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: Some(cpp_dst.clone()),
        mcp_path: Some(mcp_dst.clone()),
        is_zip: false,
    };
    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let report = install_extracted(&plan, &arch).unwrap();

    assert!(report.pulp_replaced);
    assert!(report.cpp_replaced);
    assert!(!report.cpp_created);
    assert!(report.mcp_replaced);
    assert!(!report.mcp_created);
    assert_eq!(fs::read(&pulp_dst).unwrap(), b"new-pulp");
    assert_eq!(fs::read(&cpp_dst).unwrap(), b"new-cpp");
    assert_eq!(fs::read(&mcp_dst).unwrap(), b"new-mcp");
}

fn full_archive(arch_dir: &tempfile::TempDir) -> ExtractedArchive {
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(arch_dir.path().join(cpp_basename()), b"new-cpp").unwrap();
    fs::write(arch_dir.path().join(mcp_basename()), b"new-mcp").unwrap();
    fs::write(
        arch_dir.path().join(shared_runtime_basename()),
        b"new-runtime",
    )
    .unwrap();
    fs::write(
        arch_dir.path().join(import_design_basename()),
        b"new-import",
    )
    .unwrap();
    let incoming_runtime = arch_dir.path().join("browser_capture");
    fs::create_dir_all(&incoming_runtime).unwrap();
    for filename in super::install_import_design::BROWSER_CAPTURE_RUNTIME_FILES {
        fs::write(incoming_runtime.join(filename), filename.as_bytes()).unwrap();
    }
    let incoming_contract = arch_dir
        .path()
        .join("jsx-runtime")
        .join("materialized_binding_contract.mjs");
    fs::create_dir_all(incoming_contract.parent().unwrap()).unwrap();
    fs::write(&incoming_contract, b"new-contract").unwrap();
    locate_binaries_in_archive(arch_dir.path()).unwrap()
}

#[test]
fn preflight_refuses_conflicting_payloads_before_publishing_anything() {
    let source = tempfile::tempdir().unwrap();
    let archive = full_archive(&source);
    for (name, directory) in [
        (import_design_basename(), true),
        (shared_runtime_basename(), true),
        ("browser_capture-v1", false),
        ("jsx-runtime", false),
        ("jsx-runtime/materialized_binding_contract.mjs", true),
    ] {
        let bin = tempfile::tempdir().unwrap();
        let plan = runtime_plan(bin.path());
        fs::write(&plan.self_path, b"old").unwrap();
        let conflict = bin.path().join(name);
        let sentinel = if directory {
            fs::create_dir_all(&conflict).unwrap();
            conflict.join("keep")
        } else {
            conflict.clone()
        };
        fs::write(&sentinel, b"user data").unwrap();
        let err = install_extracted_with_observer(&plan, &archive, || Ok(()), |path| {
            panic!("published {} despite {name}", path.display())
        })
        .unwrap_err();
        assert!(
            err.to_string().contains("Unsafe tool destination"),
            "{name}: {err}"
        );
        assert_eq!(fs::read(&plan.self_path).unwrap(), b"old");
        assert_eq!(fs::read(&sentinel).unwrap(), b"user data");
        assert!(!bin.path().join(".pulp-upgrade.lock").exists());
    }
}

#[cfg(unix)]
#[test]
fn a_linked_contract_directory_cannot_redirect_publication() {
    let source = tempfile::tempdir().unwrap();
    let archive = full_archive(&source);
    let bin = tempfile::tempdir().unwrap();
    let plan = runtime_plan(bin.path());
    let other = tempfile::tempdir().unwrap();
    let sentinel = other.path().join("materialized_binding_contract.mjs");
    fs::write(&sentinel, b"unrelated").unwrap();
    std::os::unix::fs::symlink(other.path(), bin.path().join("jsx-runtime")).unwrap();
    let err = install_extracted_with_observer(&plan, &archive, || Ok(()), |path| {
        panic!("unexpected publication {}", path.display())
    })
    .unwrap_err();
    assert!(err.to_string().contains("Unsafe tool destination"), "{err}");
    assert_eq!(fs::read(sentinel).unwrap(), b"unrelated");
}

#[test]
fn the_optional_broker_keeps_the_tool_reservation_until_it_returns() {
    let bin = tempfile::tempdir().unwrap();
    let source = tempfile::tempdir().unwrap();
    let plan = runtime_plan(bin.path());
    let archive = full_archive(&source);
    let (_, result) = install_with_broker(&plan, &archive, || Ok(()), || {
        assert_eq!(fs::read(&plan.self_path).unwrap(), b"new-pulp");
        let err = install_extracted(&plan, &archive).unwrap_err();
        assert!(err.to_string().contains(".pulp-upgrade.lock"), "{err}");
        ControlBrokerInstall::Replaced
    })
    .unwrap();
    assert_eq!(result, ControlBrokerInstall::Replaced);
    install_extracted(&plan, &archive).unwrap();
}

#[test]
fn install_extracted_rolls_back_every_payload_after_late_publish_failure() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    let pulp_dst = bin_dir.path().join(pulp_basename());
    let cpp_dst = bin_dir.path().join(cpp_basename());
    let mcp_dst = bin_dir.path().join(mcp_basename());
    let runtime_dst = bin_dir.path().join(shared_runtime_basename());
    let import_dst = bin_dir.path().join(import_design_basename());
    let protocol_dst = bin_dir.path().join("browser_capture-v1");
    let contract_dst = bin_dir
        .path()
        .join("jsx-runtime")
        .join("materialized_binding_contract.mjs");
    for (path, contents) in [
        (&pulp_dst, b"old-pulp".as_slice()),
        (&cpp_dst, b"old-cpp".as_slice()),
        (&mcp_dst, b"old-mcp".as_slice()),
        (&runtime_dst, b"old-runtime".as_slice()),
        (&import_dst, b"old-import".as_slice()),
    ] {
        fs::write(path, contents).unwrap();
    }
    fs::create_dir_all(&protocol_dst).unwrap();
    fs::write(protocol_dst.join("capture.mjs"), b"old-capture").unwrap();
    fs::create_dir_all(contract_dst.parent().unwrap()).unwrap();
    fs::write(&contract_dst, b"old-contract").unwrap();

    let plan = InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: Some(cpp_dst.clone()),
        mcp_path: Some(mcp_dst.clone()),
        is_zip: false,
    };
    let archive = full_archive(&arch_dir);
    let error = install_extracted_with_observer(&plan, &archive, || Ok(()), |path| {
        if path.file_name().is_some_and(|name| name == pulp_basename()) {
            Err(CliError::Other("injected late publish failure".into()))
        } else {
            Ok(())
        }
    })
    .unwrap_err();
    assert!(error.to_string().contains("injected late publish failure"));
    assert_eq!(fs::read(&pulp_dst).unwrap(), b"old-pulp");
    assert_eq!(fs::read(&cpp_dst).unwrap(), b"old-cpp");
    assert_eq!(fs::read(&mcp_dst).unwrap(), b"old-mcp");
    assert_eq!(fs::read(&runtime_dst).unwrap(), b"old-runtime");
    assert_eq!(fs::read(&import_dst).unwrap(), b"old-import");
    assert_eq!(
        fs::read(protocol_dst.join("capture.mjs")).unwrap(),
        b"old-capture"
    );
    assert_eq!(fs::read(&contract_dst).unwrap(), b"old-contract");
    assert!(!bin_dir.path().read_dir().unwrap().any(|entry| {
        entry
            .unwrap()
            .file_name()
            .to_string_lossy()
            .starts_with(".pulp-upgrade-install-")
    }));
}

#[test]
fn install_extracted_creates_cpp_when_sibling_slot_empty() {
    // Pre-swap → post-swap transition: user has only `pulp`, no
    // `pulp-cpp` yet. Install should drop pulp-cpp into the sibling
    // slot so the user's next invocation can delegate cleanly.
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();

    let pulp_dst = bin_dir.path().join(pulp_basename());
    let cpp_dst = bin_dir.path().join(cpp_basename());
    fs::write(&pulp_dst, b"old-pulp").unwrap();
    // cpp_dst intentionally absent.

    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(arch_dir.path().join(cpp_basename()), b"new-cpp").unwrap();

    let plan = InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: Some(cpp_dst.clone()),
        mcp_path: None,
        is_zip: false,
    };
    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let report = install_extracted(&plan, &arch).unwrap();

    assert!(report.pulp_replaced);
    assert!(!report.cpp_replaced);
    assert!(
        report.cpp_created,
        "first dual-binary upgrade must create pulp-cpp"
    );
    assert!(cpp_dst.exists());
    assert_eq!(fs::read(&cpp_dst).unwrap(), b"new-cpp");
}

#[test]
fn install_extracted_creates_mcp_when_sibling_slot_empty() {
    // Pre-MCP install: user has `pulp`, but no `pulp-mcp` yet.
    // Install should drop pulp-mcp into the sibling slot so the
    // Claude Code plugin's launcher can resolve the server.
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();

    let pulp_dst = bin_dir.path().join(pulp_basename());
    let mcp_dst = bin_dir.path().join(mcp_basename());
    fs::write(&pulp_dst, b"old-pulp").unwrap();
    // mcp_dst intentionally absent.

    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(arch_dir.path().join(mcp_basename()), b"new-mcp").unwrap();

    let plan = InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: None,
        mcp_path: Some(mcp_dst.clone()),
        is_zip: false,
    };
    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let report = install_extracted(&plan, &arch).unwrap();

    assert!(report.pulp_replaced);
    assert!(!report.mcp_replaced);
    assert!(
        report.mcp_created,
        "first MCP-capable upgrade must create pulp-mcp"
    );
    assert!(mcp_dst.exists());
    assert_eq!(fs::read(&mcp_dst).unwrap(), b"new-mcp");
}

#[test]
fn install_extracted_skips_cpp_when_archive_lacks_it() {
    // Pre-swap tarball: only `pulp`. Install replaces pulp; leaves
    // the (possibly absent) pulp-cpp slot alone. This is the
    // single-binary-tarball flow that pre-swap users will see when
    // they upgrade between two pre-swap versions.
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();

    let pulp_dst = bin_dir.path().join(pulp_basename());
    let cpp_dst = bin_dir.path().join(cpp_basename());
    fs::write(&pulp_dst, b"old-pulp").unwrap();

    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    // No pulp-cpp in archive.

    let plan = InstallPlan {
        version: "0.46.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: Some(cpp_dst.clone()),
        mcp_path: None,
        is_zip: false,
    };
    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let report = install_extracted(&plan, &arch).unwrap();

    assert!(report.pulp_replaced);
    assert!(!report.cpp_replaced);
    assert!(!report.cpp_created);
    assert!(
        !cpp_dst.exists(),
        "single-binary tarball must not invent pulp-cpp"
    );
}

#[test]
fn install_extracted_skips_mcp_when_archive_lacks_it() {
    // Older tarball: no `pulp-mcp`. Install replaces pulp; leaves the
    // (possibly absent) pulp-mcp slot alone.
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();

    let pulp_dst = bin_dir.path().join(pulp_basename());
    let mcp_dst = bin_dir.path().join(mcp_basename());
    fs::write(&pulp_dst, b"old-pulp").unwrap();

    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    // No pulp-mcp in archive.

    let plan = InstallPlan {
        version: "0.46.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst.clone(),
        cpp_path: None,
        mcp_path: Some(mcp_dst.clone()),
        is_zip: false,
    };
    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let report = install_extracted(&plan, &arch).unwrap();

    assert!(report.pulp_replaced);
    assert!(!report.mcp_replaced);
    assert!(!report.mcp_created);
    assert!(!mcp_dst.exists(), "older tarball must not invent pulp-mcp");
}

#[test]
fn control_broker_install_commits_only_after_reconcile() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    let pulp_dst = bin_dir.path().join(pulp_basename());
    let broker_dst = bin_dir.path().join(control_broker_basename());
    let host_dst = bin_dir.path().join(control_standalone_host_basename());
    let manifest_dst = bin_dir.path().join(control_standalone_manifest_basename());
    let runtime_dst = bin_dir.path().join(control_standalone_runtime_basename());
    fs::write(&pulp_dst, b"pulp").unwrap();
    fs::write(&broker_dst, b"old-broker").unwrap();
    fs::write(&host_dst, b"old-host").unwrap();
    fs::write(&manifest_dst, b"old-manifest").unwrap();
    fs::write(&runtime_dst, b"old-runtime").unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(
        arch_dir.path().join(control_broker_basename()),
        b"new-broker",
    )
    .unwrap();
    stage_control_companions(arch_dir.path());
    let plan = InstallPlan {
        version: "0.795.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    let archive = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let result = install_control_broker_path_with_version_probe(
        &plan,
        archive.new_control_broker.as_deref().unwrap(),
        Some((
            archive.new_control_standalone_host.as_deref().unwrap(),
            archive.new_control_standalone_manifest.as_deref().unwrap(),
            archive.new_control_standalone_runtime.as_deref().unwrap(),
        )),
        |installed, _| {
            assert_eq!(fs::read(installed).unwrap(), b"new-broker");
            Ok(())
        },
        |_| Ok(Some("0.795.0".to_owned())),
        |_| Ok(Some("0.794.0".to_owned())),
    )
    .unwrap();

    if cfg!(target_os = "macos") {
        assert_eq!(result, ControlBrokerInstall::Replaced);
        assert_eq!(fs::read(&broker_dst).unwrap(), b"new-broker");
        assert_eq!(fs::read(&host_dst).unwrap(), b"standalone-host");
        assert_eq!(fs::read(&manifest_dst).unwrap(), b"{\"schema_version\":1}");
        assert_eq!(fs::read(&runtime_dst).unwrap(), b"standalone-runtime");
        assert!(!backup_path(&broker_dst).exists());
    } else {
        assert_eq!(result, ControlBrokerInstall::NotPresent);
        assert_eq!(fs::read(&broker_dst).unwrap(), b"old-broker");
    }
}

#[test]
fn control_broker_install_restores_previous_binary_on_reconcile_failure() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    let pulp_dst = bin_dir.path().join(pulp_basename());
    let broker_dst = bin_dir.path().join(control_broker_basename());
    let host_dst = bin_dir.path().join(control_standalone_host_basename());
    let manifest_dst = bin_dir.path().join(control_standalone_manifest_basename());
    let runtime_dst = bin_dir.path().join(control_standalone_runtime_basename());
    fs::write(&pulp_dst, b"pulp").unwrap();
    fs::write(&broker_dst, b"old-broker").unwrap();
    fs::write(&host_dst, b"old-host").unwrap();
    fs::write(&manifest_dst, b"old-manifest").unwrap();
    fs::write(&runtime_dst, b"old-runtime").unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(
        arch_dir.path().join(control_broker_basename()),
        b"new-broker",
    )
    .unwrap();
    stage_control_companions(arch_dir.path());
    let plan = InstallPlan {
        version: "0.795.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    let archive = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let result = install_control_broker_path_with_version_probe(
        &plan,
        archive.new_control_broker.as_deref().unwrap(),
        Some((
            archive.new_control_standalone_host.as_deref().unwrap(),
            archive.new_control_standalone_manifest.as_deref().unwrap(),
            archive.new_control_standalone_runtime.as_deref().unwrap(),
        )),
        |_, _| Err(CliError::Other("synthetic activation failure".into())),
        |_| Ok(Some("0.795.0".to_owned())),
        |_| Ok(Some("0.794.0".to_owned())),
    );

    if cfg!(target_os = "macos") {
        let error = result.unwrap_err();
        assert!(error.to_string().contains("synthetic activation failure"));
    } else {
        assert_eq!(result.unwrap(), ControlBrokerInstall::NotPresent);
    }
    assert_eq!(fs::read(&broker_dst).unwrap(), b"old-broker");
    assert_eq!(fs::read(&host_dst).unwrap(), b"old-host");
    assert_eq!(fs::read(&manifest_dst).unwrap(), b"old-manifest");
    assert_eq!(fs::read(&runtime_dst).unwrap(), b"old-runtime");
    assert!(!backup_path(&broker_dst).exists());
}

#[test]
fn control_broker_service_rollback_restores_binary_before_prior_restart() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    let pulp_dst = bin_dir.path().join(pulp_basename());
    let broker_dst = bin_dir.path().join(control_broker_basename());
    fs::write(&pulp_dst, b"pulp").unwrap();
    fs::write(&broker_dst, b"old-broker").unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(
        arch_dir.path().join(control_broker_basename()),
        b"new-broker",
    )
    .unwrap();
    stage_control_companions(arch_dir.path());
    let plan = InstallPlan {
        version: "0.795.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp_dst,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    let archive = locate_binaries_in_archive(arch_dir.path()).unwrap();
    let restored_before_restart = std::cell::Cell::new(false);
    let result = install_control_broker_path_with_version_probe(
        &plan,
        archive.new_control_broker.as_deref().unwrap(),
        None,
        |installed, rollback_binary| {
            assert_eq!(fs::read(installed).unwrap(), b"new-broker");
            rollback_binary()?;
            assert_eq!(fs::read(installed).unwrap(), b"old-broker");
            restored_before_restart.set(true);
            Err(CliError::Other("synthetic activation failure".into()))
        },
        |_| Ok(Some("0.795.0".to_owned())),
        |_| Ok(Some("0.794.0".to_owned())),
    );

    if cfg!(target_os = "macos") {
        assert!(result.is_err());
        assert!(restored_before_restart.get());
    } else {
        assert_eq!(result.unwrap(), ControlBrokerInstall::NotPresent);
        assert!(!restored_before_restart.get());
    }
    assert_eq!(fs::read(&broker_dst).unwrap(), b"old-broker");
    assert!(!backup_path(&broker_dst).exists());
}

fn broker_lifecycle_fixture(
    installed_version: &str,
    candidate_version: &str,
) -> (tempfile::TempDir, tempfile::TempDir, InstallPlan, PathBuf) {
    let root = tempfile::tempdir().unwrap();
    let archive = tempfile::tempdir().unwrap();
    let bin = root.path().join("bin");
    let state = root.path().join("state");
    fs::create_dir_all(&bin).unwrap();
    fs::create_dir_all(state.join("operations")).unwrap();
    let pulp = bin.join(pulp_basename());
    let broker = bin.join(control_broker_basename());
    fs::write(&pulp, b"pulp").unwrap();
    fs::write(&broker, b"installed-broker").unwrap();
    fs::write(
        state.join("control-broker-service.marker"),
        format!(
            "schema=1\ninstall_root={}\nrelease_version={installed_version}\ncdhash=installed\nplist_fingerprint=fnv1a64:1\noutcome=success\nattempt_count=1\nerror_code=none\n",
            root.path().display()
        ),
    )
    .unwrap();
    fs::write(state.join("operations/terminal.json"), b"terminal").unwrap();
    fs::write(state.join("operations/running.json"), b"running").unwrap();
    let staged = archive.path().join(control_broker_basename());
    fs::write(&staged, b"candidate-broker").unwrap();
    let plan = InstallPlan {
        version: candidate_version.to_owned(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    (root, archive, plan, broker)
}

#[test]
fn broker_upgrade_preserves_durable_terminal_and_running_state() {
    let (root, archive, plan, broker) = broker_lifecycle_fixture("0.794.0", "0.795.0");
    let staged = archive.path().join(control_broker_basename());

    let result = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |installed, _| {
            assert_eq!(fs::read(installed).unwrap(), b"candidate-broker");
            Ok(())
        },
        |_| Ok(Some("0.795.0".to_owned())),
        |_| Ok(Some("0.794.0".to_owned())),
    )
    .unwrap();

    if cfg!(target_os = "macos") {
        assert_eq!(result, ControlBrokerInstall::Replaced);
        assert_eq!(fs::read(&broker).unwrap(), b"candidate-broker");
    } else {
        assert_eq!(result, ControlBrokerInstall::NotPresent);
    }
    assert_eq!(
        fs::read(root.path().join("state/operations/terminal.json")).unwrap(),
        b"terminal"
    );
    assert_eq!(
        fs::read(root.path().join("state/operations/running.json")).unwrap(),
        b"running"
    );
}

#[test]
fn broker_downgrade_refuses_without_disturbing_service_or_state() {
    let (root, archive, plan, broker) = broker_lifecycle_fixture("0.796.0", "0.795.0");
    let staged = archive.path().join(control_broker_basename());
    let reconciled = std::cell::Cell::new(false);

    let result = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |_, _| {
            reconciled.set(true);
            Ok(())
        },
        |_| Ok(Some("0.795.0".to_owned())),
        |_| Ok(Some("0.796.0".to_owned())),
    );

    if cfg!(target_os = "macos") {
        let error = result.unwrap_err();
        assert!(error.to_string().contains("refusing to downgrade"));
        assert!(!reconciled.get());
    } else {
        assert_eq!(result.unwrap(), ControlBrokerInstall::NotPresent);
    }
    assert_eq!(fs::read(&broker).unwrap(), b"installed-broker");
    assert_eq!(
        fs::read(root.path().join("state/operations/terminal.json")).unwrap(),
        b"terminal"
    );
    assert_eq!(
        fs::read(root.path().join("state/operations/running.json")).unwrap(),
        b"running"
    );
}

// The broker transaction is Darwin-only and returns NotPresent elsewhere.
#[cfg(target_os = "macos")]
#[test]
fn staged_broker_version_mismatch_refuses_before_installed_state_is_read() {
    let (root, archive, plan, broker) = broker_lifecycle_fixture("0.794.0", "0.795.0");
    let staged = archive.path().join(control_broker_basename());

    let error = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |_, _| panic!("mismatched staged broker must not reconcile"),
        |_| Ok(Some("0.793.0".to_owned())),
        |_| panic!("mismatched staged broker must not inspect installed state"),
    )
    .unwrap_err();

    assert!(error.to_string().contains("does not match installer plan"));
    assert_eq!(fs::read(&broker).unwrap(), b"installed-broker");
    assert_eq!(
        fs::read(root.path().join("state/operations/terminal.json")).unwrap(),
        b"terminal"
    );
}

#[test]
fn current_broker_without_standalone_closure_is_rejected_after_version_match() {
    let (_root, archive, mut plan, broker) = broker_lifecycle_fixture("0.803.0", "0.803.1");
    let staged = archive.path().join(control_broker_basename());
    plan.version = crate::build_info::control_standalone_host_floor().to_owned();

    let result = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |_, _| panic!("incomplete current release must not reconcile"),
        |_| Ok(Some(plan.version.clone())),
        |_| panic!("incomplete current release must not inspect installed state"),
    );

    if cfg!(target_os = "macos") {
        let error = result.unwrap_err();
        assert!(error
            .to_string()
            .contains("requires the complete Standalone runtime closure"));
    } else {
        assert_eq!(result.unwrap(), ControlBrokerInstall::NotPresent);
    }
    assert_eq!(fs::read(&broker).unwrap(), b"installed-broker");
}

#[test]
fn historical_broker_without_standalone_closure_remains_installable() {
    let (_root, archive, plan, broker) = broker_lifecycle_fixture("0.794.0", "0.803.0");
    let staged = archive.path().join(control_broker_basename());
    let reconciled = std::cell::Cell::new(false);

    let result = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |_, _| {
            reconciled.set(true);
            Ok(())
        },
        |_| Ok(Some("0.803.0".to_owned())),
        |_| Ok(Some("0.794.0".to_owned())),
    )
    .unwrap();

    if cfg!(target_os = "macos") {
        assert_eq!(result, ControlBrokerInstall::Replaced);
        assert!(reconciled.get());
        assert_eq!(fs::read(&broker).unwrap(), b"candidate-broker");
    } else {
        assert_eq!(result, ControlBrokerInstall::NotPresent);
        assert!(!reconciled.get());
        assert_eq!(fs::read(&broker).unwrap(), b"installed-broker");
    }
}

#[test]
#[cfg(target_os = "macos")]
fn competing_broker_installer_cannot_replace_the_active_transaction() {
    let (_root, archive, plan, broker) = broker_lifecycle_fixture("0.794.0", "0.795.0");
    let staged = archive.path().join(control_broker_basename());
    let _winner = ControlBrokerInstallerLock::acquire(&broker).unwrap();

    let error = install_control_broker_path_with_version_probe(
        &plan,
        &staged,
        None,
        |_, _| Ok(()),
        |_| panic!("the losing installer must not inspect the staged broker"),
        |_| panic!("the losing installer must not inspect or replace the active broker"),
    )
    .unwrap_err();

    assert!(error
        .to_string()
        .contains("another control broker installer is already active"));
    assert_eq!(fs::read(&broker).unwrap(), b"installed-broker");
}

#[test]
fn broker_version_comparison_fails_closed_for_unversioned_release() {
    let (_, _, plan, _) = broker_lifecycle_fixture("0.794.0", "development");
    let error = refuse_downgrade(&plan.version, Some("0.794.0")).unwrap_err();
    assert!(error.to_string().contains("cannot compare"));
}

#[cfg(target_os = "macos")]
#[test]
fn missing_broker_recovery_resolves_home_but_not_links_below_it() {
    use std::os::unix::fs::symlink;
    let sandbox = tempfile::tempdir().unwrap();
    let home = sandbox.path().join("real");
    let alias = sandbox.path().join("alias");
    let root = home.join(".pulp");
    fs::create_dir_all(root.join("bin")).unwrap();
    symlink(&home, &alias).unwrap();
    let launcher = alias.join(".pulp/bin").join(pulp_basename());
    fs::write(&launcher, b"launcher").unwrap();
    let recover = || {
        let plan = InstallPlan::for_launcher(
            crate::build_info::control_broker_floor(),
            launcher.canonicalize().unwrap(),
        );
        recover_legacy_control_broker_once_with(
            &plan,
            &alias,
            || Err(CliError::Other("private fetch reached".into())),
            |_, _| panic!("recovery must stop before activation"),
        )
    };
    let marker = root.join("state/control-broker-legacy-transition.marker");
    let elsewhere = sandbox.path().join("other");
    fs::rename(&root, &elsewhere).unwrap();
    symlink(&elsewhere, &root).unwrap();
    assert_eq!(recover().unwrap(), LegacyControlBrokerRecovery::NotNeeded);
    assert!(!marker.exists());

    fs::remove_file(&root).unwrap();
    fs::rename(&elsewhere, &root).unwrap();
    assert!(recover()
        .unwrap_err()
        .to_string()
        .contains("private fetch reached"));
    assert!(marker.is_file());
    assert_eq!(
        recover().unwrap(),
        LegacyControlBrokerRecovery::AlreadyAttempted { succeeded: false }
    );
}

#[test]
fn legacy_transition_recovers_once_for_exact_canonical_release() {
    let home = tempfile::tempdir().unwrap();
    let bin = home.path().join(".pulp/bin");
    let archive_dir = tempfile::tempdir().unwrap();
    fs::create_dir_all(&bin).unwrap();
    let pulp = bin.join(pulp_basename());
    fs::write(&pulp, b"pulp").unwrap();
    fs::write(archive_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(
        archive_dir.path().join(control_broker_basename()),
        b"broker",
    )
    .unwrap();
    stage_control_companions(archive_dir.path());
    let plan = InstallPlan {
        version: crate::build_info::control_broker_floor().into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    let recovered = recover_legacy_control_broker_once_with_installer(
        &plan,
        home.path(),
        || locate_binaries_in_archive(archive_dir.path()),
        |plan, archive| {
            let broker = archive.new_control_broker.as_ref().unwrap();
            fs::copy(
                broker,
                plan.self_path
                    .parent()
                    .unwrap()
                    .join(control_broker_basename()),
            )
            .unwrap();
            Ok(ControlBrokerInstall::Created)
        },
    )
    .unwrap();

    if cfg!(target_os = "macos") {
        assert_eq!(recovered, LegacyControlBrokerRecovery::Recovered);
        assert_eq!(
            fs::read(bin.join(control_broker_basename())).unwrap(),
            b"broker"
        );
        let second = recover_legacy_control_broker_once_with(
            &plan,
            home.path(),
            || panic!("successful transition must not fetch again"),
            |_, _| panic!("successful transition must not reconcile again"),
        )
        .unwrap();
        assert_eq!(second, LegacyControlBrokerRecovery::NotNeeded);
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let marker = home
                .path()
                .join(".pulp/state/control-broker-legacy-transition.marker");
            assert_eq!(
                fs::metadata(marker).unwrap().permissions().mode() & 0o777,
                0o600
            );
        }
    } else {
        assert_eq!(recovered, LegacyControlBrokerRecovery::NotNeeded);
    }
}

#[test]
fn legacy_transition_failure_marker_suppresses_repeated_fetch() {
    let home = tempfile::tempdir().unwrap();
    let bin = home.path().join(".pulp/bin");
    fs::create_dir_all(&bin).unwrap();
    let pulp = bin.join(pulp_basename());
    fs::write(&pulp, b"pulp").unwrap();
    let plan = InstallPlan {
        version: crate::build_info::control_broker_floor().into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: pulp,
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    let first = recover_legacy_control_broker_once_with(
        &plan,
        home.path(),
        || Err(CliError::Other("synthetic download failure".into())),
        |_, _| Ok(()),
    );

    if cfg!(target_os = "macos") {
        assert!(first
            .unwrap_err()
            .to_string()
            .contains("synthetic download failure"));
        let second = recover_legacy_control_broker_once_with(
            &plan,
            home.path(),
            || panic!("hard failure marker must suppress a repeated fetch"),
            |_, _| panic!("hard failure marker must suppress reconciliation"),
        )
        .unwrap();
        assert_eq!(
            second,
            LegacyControlBrokerRecovery::AlreadyAttempted { succeeded: false }
        );
    } else {
        assert_eq!(first.unwrap(), LegacyControlBrokerRecovery::NotNeeded);
    }
}

#[test]
fn install_plan_from_version_resolves_self_and_sibling() {
    let plan = InstallPlan::from_version("0.50.0").unwrap();
    assert_eq!(plan.version, "0.50.0");
    assert!(plan.url.contains("/v0.50.0/"));
    assert_eq!(plan.is_zip, cfg!(target_os = "windows"));
    // self_path is the test binary; sibling is its parent + cpp_basename().
    let sib = plan.cpp_path.expect("test binary must have a parent");
    assert_eq!(sib.parent(), plan.self_path.parent());
    assert_eq!(sib.file_name().unwrap(), cpp_basename());
    let mcp = plan.mcp_path.expect("test binary must have a parent");
    assert_eq!(mcp.parent(), plan.self_path.parent());
    assert_eq!(mcp.file_name().unwrap(), mcp_basename());
}

#[test]
fn looks_like_build_artifact_detects_cargo_target() {
    assert!(looks_like_build_artifact(Path::new(
        "/Users/x/proj/target/release/pulp"
    )));
    assert!(looks_like_build_artifact(Path::new(
        "/tmp/pulp-validate/experimental/pulp-rs/target/release/deps/pulp_rs-abcd1234"
    )));
    // The CMake build's cargo target dir, where ctest runs the tests from.
    assert!(looks_like_build_artifact(Path::new(
        "/w/pulp/build/experimental/pulp-rs/cargo-target/debug/pulp"
    )));
    assert!(!looks_like_build_artifact(Path::new("/usr/local/bin/pulp")));
    assert!(!looks_like_build_artifact(Path::new(
        "/opt/pulp/bin/pulp-cpp"
    )));
    assert!(!looks_like_build_artifact(Path::new(
        "C:\\Program Files\\Pulp\\bin\\pulp.exe"
    )));
}

#[test]
fn install_extracted_refuses_target_dir_without_live_override() {
    // Build a plan whose self_path lives under a `target/`
    // component. Without PULP_UPGRADE_INSTALL_LIVE the swap must
    // refuse to run.
    let arch_dir = tempfile::tempdir().unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new").unwrap();
    let archive = locate_binaries_in_archive(arch_dir.path()).unwrap();

    let plan = InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: PathBuf::from("/some/proj/target/release/pulp"),
        cpp_path: None,
        mcp_path: None,
        is_zip: false,
    };
    // Make sure the override env var isn't set from a parallel test.
    let _env = crate::test_support::EnvVarGuard::unset("PULP_UPGRADE_INSTALL_LIVE");
    let err = install_extracted(&plan, &archive).unwrap_err();
    assert!(
        err.to_string().contains("cargo build artifact"),
        "expected build-artifact guard, got: {err}"
    );
}

#[test]
fn backup_path_appends_dot_bak() {
    assert_eq!(
        backup_path(Path::new("/x/y/pulp")),
        PathBuf::from("/x/y/pulp.bak")
    );
    assert_eq!(
        backup_path(Path::new("C:\\bin\\pulp.exe")),
        PathBuf::from("C:\\bin\\pulp.exe.bak")
    );
}

fn runtime_plan(bin_dir: &Path) -> InstallPlan {
    InstallPlan {
        version: "0.50.0".into(),
        url: "ignored".into(),
        asset: "ignored".into(),
        self_path: bin_dir.join(pulp_basename()),
        cpp_path: Some(bin_dir.join(cpp_basename())),
        mcp_path: None,
        is_zip: false,
    }
}

#[test]
fn another_upgrade_cannot_publish_between_siblings() {
    let bin = tempfile::tempdir().unwrap();
    let plan = runtime_plan(bin.path());
    let make = |dir: &Path, bytes: &[u8]| {
        fs::write(dir.join(pulp_basename()), bytes).unwrap();
        fs::write(dir.join(cpp_basename()), bytes).unwrap();
        locate_binaries_in_archive(dir).unwrap()
    };
    let a = tempfile::tempdir().unwrap();
    let b = tempfile::tempdir().unwrap();
    let first = make(a.path(), b"first");
    let second = make(b.path(), b"second");
    let mut seen = 0;
    install_extracted_with_observer(&plan, &first, || Ok(()), |_| {
        let error = install_extracted(&plan, &second).unwrap_err().to_string();
        assert!(error.contains(".pulp-upgrade.lock"), "{error}");
        assert!(
            error.contains("remove only the empty lock directory"),
            "{error}"
        );
        seen += 1;
        Ok(())
    })
    .unwrap();
    assert_eq!(seen, 2);
    let pair = [&plan.self_path, plan.cpp_path.as_ref().unwrap()];
    for tool in pair {
        assert_eq!(fs::read(tool).unwrap(), b"first");
    }
    install_extracted(&plan, &second).unwrap();
    for tool in pair {
        assert_eq!(fs::read(tool).unwrap(), b"second");
    }
}

#[test]
fn install_extracted_installs_the_shared_runtime_beside_its_binaries() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    fs::write(bin_dir.path().join(pulp_basename()), b"old-pulp").unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(arch_dir.path().join(cpp_basename()), b"new-cpp").unwrap();
    fs::write(
        arch_dir.path().join(shared_runtime_basename()),
        b"new-runtime",
    )
    .unwrap();

    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    install_extracted(&runtime_plan(bin_dir.path()), &arch).unwrap();

    assert_eq!(
        fs::read(bin_dir.path().join(shared_runtime_basename())).unwrap(),
        b"new-runtime",
        "pulp-cpp loads the runtime from its own directory; an upgrade must put it there"
    );
}

#[cfg(unix)]
#[test]
fn install_extracted_replaces_a_runtime_symlink_with_the_release_runtime() {
    let bin_dir = tempfile::tempdir().unwrap();
    let elsewhere = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    fs::write(bin_dir.path().join(pulp_basename()), b"old-pulp").unwrap();
    let stale = elsewhere.path().join(shared_runtime_basename());
    fs::write(&stale, b"stale-runtime").unwrap();
    std::os::unix::fs::symlink(&stale, bin_dir.path().join(shared_runtime_basename())).unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();
    fs::write(
        arch_dir.path().join(shared_runtime_basename()),
        b"new-runtime",
    )
    .unwrap();

    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    install_extracted(&runtime_plan(bin_dir.path()), &arch).unwrap();

    let dst = bin_dir.path().join(shared_runtime_basename());
    assert!(!fs::symlink_metadata(&dst).unwrap().file_type().is_symlink());
    assert_eq!(fs::read(&dst).unwrap(), b"new-runtime");
    assert_eq!(
        fs::read(&stale).unwrap(),
        b"stale-runtime",
        "the link target is left alone"
    );
}

#[test]
fn install_extracted_without_a_shipped_runtime_leaves_the_slot_alone() {
    let bin_dir = tempfile::tempdir().unwrap();
    let arch_dir = tempfile::tempdir().unwrap();
    fs::write(bin_dir.path().join(pulp_basename()), b"old-pulp").unwrap();
    fs::write(arch_dir.path().join(pulp_basename()), b"new-pulp").unwrap();

    let arch = locate_binaries_in_archive(arch_dir.path()).unwrap();
    assert!(arch.shared_runtime.is_none());
    install_extracted(&runtime_plan(bin_dir.path()), &arch).unwrap();
    assert!(!bin_dir.path().join(shared_runtime_basename()).exists());
}

#[test]
fn windows_uses_its_own_tar_when_it_has_one() {
    let root = tempfile::tempdir().unwrap();
    assert_eq!(windows_tar_program(root.path()), PathBuf::from("tar"));

    let system32 = root.path().join("System32");
    fs::create_dir(&system32).unwrap();
    let tar = system32.join("tar.exe");
    fs::write(&tar, b"").unwrap();
    assert_eq!(windows_tar_program(root.path()), tar);
}
