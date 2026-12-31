#!/usr/bin/env python3
"""Regression tests for the release-pipeline failure modes (#720, #724).

Three distinct failures were silently breaking the release pipeline:

1. **sign-and-release.yml** ran the full ctest suite, which includes
   auval-Pulp* validation tests. On hosted GitHub macOS runners, the
   freshly-installed .component bundle is not picked up by the
   AudioComponentRegistrar consistently, so auval returns "Cannot get
   Component's Name strings / Error -50" and the pipeline fails before
   it ever reaches the sign / notarize / publish steps. The dedicated
   `validate.yml` workflow already owns those validation gates on PRs
   (with the documented codesigning caveat).

2. **release-cli.yml** built the Linux pulp binary with
   PULP_BUILD_WEBVIEW=ON. Because pulp-view is a STATIC library and
   webkit2gtk is PRIVATE-linked into it, CMake propagates the dep to
   the final pulp-cli link line, so the CLI binary ends up dynamically
   linked against libjavascriptcoregtk-4.1.so.0. The smoke runner does
   not have webkit2gtk installed, so the artifact fails immediately
   with "error while loading shared libraries: libjavascriptcoregtk".
   Pulp's documented JS engine policy (CLAUDE.md) is QuickJS on Linux,
   so the CLI must not link JSC-GTK at all.

3. **sign-and-release.yml** had no `permissions:` block, so the job
   inherited a read-only GITHUB_TOKEN. The final `Create GitHub
   Release` step (softprops/action-gh-release@v2 with
   release mutation) then failed with "Resource not
   accessible by integration" — the generate-release-notes endpoint
   requires contents:write. Every prior step succeeded, but the
   pipeline still exited non-zero and macOS artifacts never landed on
   the release. Filed as pulp #724 after v0.41.1 exposed the gap (the
   Linux + auval fixes got past the earlier failures, surfacing this
   one).

These tests assert the workflow keeps the load-bearing flags so a
future edit cannot silently re-introduce any of the failure modes.

Run:
    python3 tools/scripts/test_release_workflow_test_step.py
"""

from __future__ import annotations

import dataclasses
import json
import os
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

import yaml


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
SIGN_AND_RELEASE = REPO_ROOT / ".github" / "workflows" / "sign-and-release.yml"
RELEASE_CLI = REPO_ROOT / ".github" / "workflows" / "release-cli.yml"
RELEASE_DRY_RUN = REPO_ROOT / ".github" / "workflows" / "release-dry-run.yml"
RELEASE_PUBLISH = REPO_ROOT / ".github" / "workflows" / "release-publish.yml"
RELEASE_PATH_PR_GATE = REPO_ROOT / ".github" / "workflows" / "release-path-pr-gate.yml"
RELEASE_CLI_LOCAL = REPO_ROOT / "tools" / "scripts" / "release-cli-local.sh"
INSTALL_CONSUMER_SMOKE = REPO_ROOT / ".github" / "workflows" / "install-consumer-smoke.yml"
CONTROL_SHIPPING_NATIVE = REPO_ROOT / ".github" / "workflows" / "control-shipping-native.yml"
INTEL_VM_CROSS_BUILD = REPO_ROOT / "tools" / "ci" / "intel-vm-cross-build.sh"
PULP_PROFILES = REPO_ROOT / "tools" / "cmake" / "PulpProfiles.cmake"
BUILD_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "build.yml"
AUTO_RELEASE = REPO_ROOT / ".github" / "workflows" / "auto-release.yml"
WATCHDOG_REAPER = REPO_ROOT / ".github" / "workflows" / "watchdog-reaper.yml"
VERSION_SKILL_CHECK = REPO_ROOT / ".github" / "workflows" / "version-skill-check.yml"
VERSION_AT_LAND = REPO_ROOT / ".github" / "workflows" / "version-at-land.yml"
RELEASE_SIGNING_HELPER = REPO_ROOT / "tools" / "scripts" / "configure_release_bot_ssh_signing.sh"
SHIPYARD_CONFIG = REPO_ROOT / ".shipyard" / "config.toml"
RENDER_TOOLCHAIN_SKILL = (
    REPO_ROOT / ".agents" / "skills" / "render-toolchain-update" / "SKILL.md"
)


def unix_package_source(case: unittest.TestCase) -> str:
    """release-cli.yml's Unix package step plus the shared script it runs."""
    run_block = case._find_step_run("Package CLI (Unix)")
    case.assertIn('bash "$PULP_RELEASE_PACKAGE_SCRIPT"', run_block)
    script = (REPO_ROOT / "tools/ci/release_package_cli.sh").read_text(encoding="utf-8")
    return run_block + "\n" + script


class SignAndReleaseNoTestGate(unittest.TestCase):
    """sign-and-release.yml must NOT re-run the unit-test suite.

    Supersedes the original #720 design (run ctest minus the `validation`
    label). The release-artifact build is NOT a test gate: a tagged commit has
    already passed the FULL suite on the PR/merge gate (self-hosted lane with
    real GPU/display/iOS-SDK). Re-running ctest on a HEADLESS GitHub-hosted
    runner is redundant AND fails on environment-only tests that pass on real
    hardware — #720 already carved out the auval `validation` label for exactly
    this reason, then more hardware-dependent tests (Skia-raster screenshot,
    cmake-require-gpu, cmake-ios-hostapp-links) kept silently breaking Releases
    (v0.372–v0.391). Excluding labels one-by-one is unbounded whack-a-mole; the
    correct invariant is "don't run the suite here at all." The Build step is the
    release-config compile smoke, validate.yml gates the format validators on PR,
    and a headless-safe built-artifact smoke is the recommended replacement gate.
    """

    def setUp(self) -> None:
        self.assertTrue(
            SIGN_AND_RELEASE.exists(),
            f"missing workflow file: {SIGN_AND_RELEASE}",
        )
        self.text = SIGN_AND_RELEASE.read_text()

    def test_no_ctest_unit_run_step(self) -> None:
        """Guard against re-introducing a `name: Test` step that runs ctest —
        the headless whack-a-mole that blocked GitHub Releases v0.372–v0.391."""
        pattern = re.compile(
            r"-\s*name:\s*Test\s*\n"
            r"(?:\s*#[^\n]*\n)*"
            r"\s*run:\s*(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        if match and "ctest" in match.group(1):
            self.fail(
                "sign-and-release.yml re-introduced a `name: Test` step that "
                "runs ctest. The release build is not a test gate — tests gate "
                "at PR on real hardware; re-running the suite on the headless "
                "release runner manufactures environment-only failures that "
                "silently block Releases. Smoke the built ARTIFACT instead.\n"
                f"Found run block:\n{match.group(1)}"
            )

    def test_appcast_writer_does_not_generate_release_notes(self) -> None:
        self.assertNotIn(
            "generate_release_notes: true",
            self.text,
            "sign-and-release.yml only attaches appcast.xml. release-cli.yml "
            "owns the humanized body plus GitHub generated notes; generating "
            "notes here can duplicate the What's Changed block depending on "
            "which workflow updates the draft last.",
        )


class SignAndReleaseSkipsWithoutSigningInputs(unittest.TestCase):
    """With no signing or notary secret the macOS job signs nothing, so it must
    not take a release runner. Executes the real preflight step body."""

    SECRETS = ("MACOS_CERTIFICATE", "MACOS_CERTIFICATE_PWD", "KEYCHAIN_PASSWORD",
               "SIGNING_IDENTITY", "APPLE_ID", "APPLE_TEAM_ID", "APPLE_PASSWORD")

    def setUp(self) -> None:
        self.doc = yaml.safe_load(SIGN_AND_RELEASE.read_text(encoding="utf-8"))
        resolver = self.doc["jobs"]["resolve-macos-runner"]
        self.preflight = next(s for s in resolver["steps"] if s.get("id") == "preflight")
        self.resolver = resolver

    def _decide(self, **env: str) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            base = {k: v for k, v in os.environ.items() if k not in self.SECRETS}
            base.update({"GITHUB_OUTPUT": str(out), "UNSIGNED_POLICY": "mark", **env})
            proc = subprocess.run(["/bin/bash", "-c", self.preflight["run"]],
                                  env=base, capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            return out.read_text().strip()

    def test_the_preflight_reads_every_secret_the_signing_job_reads(self) -> None:
        self.assertEqual(set(self.preflight["env"]) - {"UNSIGNED_POLICY"}, set(self.SECRETS))

    def test_no_secret_skips_the_macos_job(self) -> None:
        self.assertEqual(self._decide(), "build=false")

    def test_any_secret_or_a_strict_policy_runs_it(self) -> None:
        for name in self.SECRETS:
            with self.subTest(secret=name):
                self.assertEqual(self._decide(**{name: "x"}), "build=true")
        self.assertEqual(self._decide(UNSIGNED_POLICY="fail"), "build=true")

    def test_the_macos_job_is_gated_on_the_decision(self) -> None:
        self.assertEqual(self.resolver["outputs"]["build"],
                         "${{ steps.preflight.outputs.build }}")
        self.assertEqual(self.doc["jobs"]["build-and-sign-macos"]["if"],
                         "needs.resolve-macos-runner.outputs.build == 'true'")


class ReleaseCliDispatchAttestsItsTag(unittest.TestCase):
    """A workflow_dispatch must run on the tag it publishes.

    GitHub derives build provenance from the OIDC run context — the ref the
    workflow file was loaded from — not from whatever `actions/checkout` fetches
    afterwards. So a dispatch from `main` attests `refs/heads/main` and main's
    HEAD commit even though it built the tag's sources, and the artifact is
    labelled with a commit whose tree never produced it.

    v0.832.0 shipped that way: its provenance records
    `git+.../pulp@refs/heads/main` with main's HEAD, the tag commit appears in no
    attestation, and a consumer running
    `gh attestation verify --source-digest <tag commit>` correctly refuses it.
    That is the laundering shape --source-digest exists to reject, so the guard
    belongs on the producing side.

    This asserts the guard exists, is scoped to workflow_dispatch, compares
    against github.sha, and runs before anything is built.
    """

    def setUp(self) -> None:
        self.assertTrue(RELEASE_CLI.exists(), f"missing workflow file: {RELEASE_CLI}")
        self.document = yaml.safe_load(RELEASE_CLI.read_text())

    def _guard(self) -> tuple[int, dict]:
        steps = self.document["jobs"]["resolve-macos-runner"]["steps"]
        for index, step in enumerate(steps):
            run = step.get("run") or ""
            if "RUN_SHA" in run and "tag_sha" in run:
                return index, step
        self.fail(
            "release-cli.yml must refuse a workflow_dispatch whose run ref is not "
            "the tag it publishes; without it the release's provenance names the "
            "dispatch ref instead of the tag commit and is unverifiable downstream."
        )

    def test_guard_is_scoped_to_dispatch_and_compares_the_tag_commit(self) -> None:
        _, step = self._guard()
        self.assertIn("workflow_dispatch", str(step.get("if", "")))
        run = step["run"]
        self.assertIn("$RUN_SHA", run)
        self.assertIn("exit 1", run)
        env = step.get("env") or {}
        self.assertIn("github.sha", str(env.get("RUN_SHA", "")))
        self.assertIn("inputs.version", str(env.get("RELEASE_VERSION", "")))
        self.assertIn('expected_ref="refs/tags/$RELEASE_VERSION"', step["run"])
        self.assertIn('if [ "$RUN_REF" != "$expected_ref" ]', step["run"])

    def _run_guard(self, *, run_ref: str, run_sha: str, tag_sha: str) -> subprocess.CompletedProcess[str]:
        _, step = self._guard()
        with tempfile.TemporaryDirectory() as tmp:
            fake_gh = Path(tmp) / "gh"
            fake_gh.write_text(
                "#!/bin/sh\nprintf '%s\\n' \"$TAG_SHA\"\n",
                encoding="utf-8",
            )
            fake_gh.chmod(0o755)
            env = os.environ.copy()
            env.update(
                {
                    "PATH": f"{tmp}{os.pathsep}{env['PATH']}",
                    "TAG_SHA": tag_sha,
                    "REPO": "Generous-Corp/pulp",
                    "RELEASE_VERSION": "v1.2.3",
                    "RUN_SHA": run_sha,
                    "RUN_REF": run_ref,
                }
            )
            return subprocess.run(
                ["/bin/bash", "-c", step["run"]],
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
            )

    def test_guard_rejects_branch_dispatch_at_the_tag_commit(self) -> None:
        result = self._run_guard(
            run_ref="refs/heads/main",
            run_sha="abc123",
            tag_sha="abc123",
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("exact tag ref refs/tags/v1.2.3", result.stdout + result.stderr)

    def test_guard_accepts_matching_tag_dispatch_at_the_tag_commit(self) -> None:
        result = self._run_guard(
            run_ref="refs/tags/v1.2.3",
            run_sha="abc123",
            tag_sha="abc123",
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("dispatch ref matches v1.2.3", result.stdout)

    def test_guard_runs_before_the_build_job(self) -> None:
        # resolve-macos-runner gates build-cli, so a guard there stops every leg.
        needs = self.document["jobs"]["build-cli"].get("needs")
        needs = [needs] if isinstance(needs, str) else list(needs or [])
        self.assertIn(
            "resolve-macos-runner",
            needs,
            "the guard only protects the release if build-cli depends on the job "
            "that carries it",
        )


class ReleaseCliChecksOutLfBytes(unittest.TestCase):
    """release-cli.yml must pin LF bytes BEFORE the build-cli checkout.

    Git for Windows ships core.autocrlf=true, so a checkout rewrites every LF
    to CRLF. Any release digest pinned over a text file then hashes to bytes no
    pin can describe. v0.832.0's Windows legs failed with "pulp-sdk/share/pulp/
    gpu-recipes.yaml differs from the selected release catalog digest" while the
    Linux legs passed on the same commit, and every text member of a published
    Windows archive measures 100% CRLF with byte counts closing exactly.

    The step is load-bearing and ordering-sensitive: `git config --global` only
    affects a checkout that happens AFTER it. This asserts both that it exists
    and that it precedes the checkout, so a reorder cannot silently disarm it.
    """

    def setUp(self) -> None:
        self.assertTrue(RELEASE_CLI.exists(), f"missing workflow file: {RELEASE_CLI}")
        self.document = yaml.safe_load(RELEASE_CLI.read_text())
        self.steps = self.document["jobs"]["build-cli"]["steps"]

    def test_build_cli_disables_autocrlf_before_checkout(self) -> None:
        config_index = None
        checkout_index = None
        for index, step in enumerate(self.steps):
            run = step.get("run") or ""
            if "core.autocrlf" in run and "false" in run and config_index is None:
                config_index = index
            if str(step.get("uses", "")).startswith("actions/checkout") and (
                checkout_index is None
            ):
                checkout_index = index
        self.assertIsNotNone(
            checkout_index, "build-cli has no actions/checkout step to protect"
        )
        self.assertIsNotNone(
            config_index,
            "build-cli must set `git config --global core.autocrlf false` so the "
            "Windows checkout keeps upstream LF bytes; without it the release "
            "archive verifier fails on the gpu-recipes.yaml catalog digest.",
        )
        self.assertLess(
            config_index,
            checkout_index,
            "core.autocrlf must be set BEFORE the checkout — a `git config` after "
            "it cannot undo line endings already written to the working tree.",
        )


class ReleaseCliLinuxNoWebView(unittest.TestCase):
    """release-cli.yml must NOT pass PULP_BUILD_WEBVIEW=ON on Linux.

    Regression for issue #720 part 2. When pulp-view (a STATIC archive)
    is built with WebView=ON on Linux, webkit2gtk is PRIVATE-linked
    into it; CMake propagates that PRIVATE dep to executables that
    link the static lib, so the CLI binary ends up dynamically linked
    against libjavascriptcoregtk-4.1.so.0 — which is not installed on
    smoke runners or most user machines.

    The fix is to pick PULP_BUILD_WEBVIEW=OFF for the CLI build on
    Linux (the SDK build re-enables WebView in a separate build dir).
    This test asserts the conditional stays in place.
    """

    def setUp(self) -> None:
        self.assertTrue(
            RELEASE_CLI.exists(),
            f"missing workflow file: {RELEASE_CLI}",
        )
        self.text = RELEASE_CLI.read_text()

    def test_linux_cli_build_disables_webview(self) -> None:
        """The Configure step on Linux must select WebView=OFF.

        Accept any expression that resolves to OFF for Linux:
        - `runner.os == 'Linux' && '-DPULP_BUILD_WEBVIEW=OFF'`
        - explicit per-platform if-blocks setting OFF on Linux
        """
        # Accept the matrix conditional shape used today.
        ternary_off = re.search(
            r"runner\.os\s*==\s*'Linux'\s*&&\s*'-DPULP_BUILD_WEBVIEW=OFF'",
            self.text,
        )
        # Accept an alternative explicit step-level conditional.
        per_platform_off = re.search(
            r"if:\s*runner\.os\s*==\s*'Linux'[^\n]*\n[\s\S]{1,400}?-DPULP_BUILD_WEBVIEW=OFF",
            self.text,
        )
        self.assertTrue(
            ternary_off or per_platform_off,
            "release-cli.yml must build the Linux CLI with "
            "-DPULP_BUILD_WEBVIEW=OFF (issue #720). Without this, the "
            "static pulp-view archive transitively pulls libwebkit2gtk -> "
            "libjavascriptcoregtk-4.1 into the CLI binary's link line, "
            "and the artifact fails on every machine without webkit2gtk "
            "installed (i.e. the smoke runner and most user machines).",
        )

    def test_sdk_build_enables_webview(self) -> None:
        """The SDK build must still produce WebView symbols.

        After splitting CLI/SDK builds for #720, the SDK tarball must
        still ship WebViewPanel + make_webview_embedded_resource_fetcher
        symbols in the split view-core archive so plugin authors can use
        WebView through the SDK.
        """
        # Either a separate `build-sdk` configure with WebView=ON, or
        # the original single configure with WebView=ON, is acceptable.
        sdk_build_dir = re.search(
            r"-B\s*build-sdk[\s\S]{1,400}?-DPULP_BUILD_WEBVIEW=ON",
            self.text,
        )
        self.assertTrue(
            sdk_build_dir,
            "release-cli.yml must reconfigure for the SDK build with "
            "PULP_BUILD_WEBVIEW=ON so the SDK tarball still ships "
            "WebViewPanel symbols. See the `Prepare SDK build dir (Linux)` "
            "step in release-cli.yml.",
        )

    def test_sdk_symbol_check_scans_core_and_webview_archives(self) -> None:
        """The WebView symbols may live in view-core (pre-split backfills)
        or in the pulp-view-webview archive (current layout) — the gate
        must scan both, and must not regress to the umbrella pulp-view
        archive."""
        self.assertIn("sdk-staging/lib/libpulp-view-core.a", self.text)
        self.assertIn("sdk-staging/lib/libpulp-view-webview.a", self.text)
        self.assertIn("sdk-staging/lib/pulp-view-core.lib", self.text)
        self.assertIn("sdk-staging/lib/pulp-view-webview.lib", self.text)
        self.assertNotIn(
            'data = Path("sdk-staging/lib/libpulp-view.a").read_bytes()',
            self.text,
        )
        self.assertNotIn(
            "Path(r'sdk-staging/lib/pulp-view.lib').read_bytes(); "
            "assert b'WebViewPanel'",
            self.text,
        )

    def test_cli_and_sdk_builds_configure_through_the_release_profile(self) -> None:
        # One CLI configure plus the Linux and macOS/Windows SDK configures.
        self.assertGreaterEqual(
            self.text.count("-DPULP_PROFILE=release"),
            3,
            "release-cli.yml must configure the CLI and both SDK release "
            "steps with -DPULP_PROFILE=release.",
        )
        # The profile owns these; a copy drifting back here would silently
        # shadow PulpProfiles.cmake as the source of truth.
        for option in profile_enforced_options():
            self.assertNotIn(f"-D{option}=", self.text)

    def test_arm64_sdk_exports_gpu_convolution_catalog(self) -> None:
        """The Apple-Silicon GPU SDK must advertise its opt-in host route."""
        self.assertIn(
            "-DPULP_HOST_ENABLE_GPU_CONVOLUTION=ON",
            self.text,
            "darwin-arm64 SDK releases must generate the GPU Forge catalog "
            "consumed by Forge's fail-closed GPU capability gate.",
        )

    def test_vellum_staging_check_uses_the_darwin_matrix_platform(self) -> None:
        """The Vellum lock check must select darwin-x64 on the Intel leg."""
        workflow = yaml.safe_load(self.text)
        steps = {step.get("name"): step for step in workflow["jobs"]["build-cli"]["steps"]}
        run = steps["Build SDK tarball (Unix)"]["run"]
        self.assertIn(
            "python3 tools/scripts/check_vellum_sdk_staging.py sdk-staging --lock pulp.lock",
            run,
        )
        self.assertIn('--platform "$MATRIX_PLATFORM"', run)

    def test_gpu_release_builds_ship_direct_renderer_doctor_probe(self) -> None:
        workflow = yaml.safe_load(self.text)
        steps = {step.get("name"): step for step in
                 workflow["jobs"]["build-cli"]["steps"]}
        cli_configure = steps["Configure (CLI, no WebView on Linux)"]["run"]
        linux_sdk = steps["Prepare SDK build dir (Linux)"]["run"]
        mac_sdk = steps["Prepare SDK build dir (macOS)"]["run"]
        self.assertIn('SCENE3D="-DPULP_ENABLE_SCENE3D=ON"', cli_configure)
        self.assertIn("$SCENE3D", cli_configure)
        self.assertIn("-DPULP_ENABLE_SCENE3D=OFF", linux_sdk)
        self.assertNotIn("-DPULP_ENABLE_SCENE3D=ON", linux_sdk)
        self.assertIn("-DPULP_ENABLE_SCENE3D=OFF", mac_sdk)
        self.assertNotIn("-DPULP_ENABLE_SCENE3D=ON", mac_sdk)
        self.assertIn("-DPULP_RUST_CLI_TARGET=x86_64-apple-darwin", mac_sdk)

    def test_release_rehearsals_compile_renderer_doctor_probe(self) -> None:
        dry_run = RELEASE_DRY_RUN.read_text(encoding="utf-8")
        path_gate = RELEASE_PATH_PR_GATE.read_text(encoding="utf-8")
        self.assertIn("-DPULP_ENABLE_SCENE3D=ON", dry_run)
        self.assertIn('SCENE3D="-DPULP_ENABLE_SCENE3D=ON"', path_gate)
        self.assertIn("$SCENE3D", path_gate)

    def test_local_release_separates_scene3d_cli_from_sdk(self) -> None:
        local = RELEASE_CLI_LOCAL.read_text(encoding="utf-8")
        self.assertIn('MAC_SDK_BUILD_DIR="$REPO_ROOT/build-release-sdk"', local)
        self.assertIn("-DPULP_ENABLE_SCENE3D=ON", local)
        self.assertIn("-DPULP_ENABLE_SCENE3D=OFF", local)
        self.assertIn('cmake --build "$MAC_SDK_BUILD_DIR"', local)
        self.assertIn('cmake --install "$MAC_SDK_BUILD_DIR"', local)
        self.assertNotIn('cmake --install "$MAC_BUILD_DIR"', local)

    def test_cli_and_sdk_build_ship_inspector_sdk(self) -> None:
        self.assertGreaterEqual(
            self.text.count("-DPULP_ENABLE_INSPECTOR=ON"),
            2,
            "release-cli.yml must enable the inspector component for both "
            "release configure steps because release_product_matrix.json "
            "promises the installed pulp-inspect archive family.",
        )
        matrix = json.loads(
            (REPO_ROOT / "tools/scripts/release_product_matrix.json").read_text(
                encoding="utf-8"
            )
        )
        floor = matrix["inspector_sdk_floor"]
        self.assertGreaterEqual(self.text.count(floor), 2)
        self.assertIn(
            'selected["inspector_sdk_floor"] = authoritative["inspector_sdk_floor"]',
            self.text,
        )
        self.assertIn(
            'selected["control_broker_floor"] = authoritative["control_broker_floor"]',
            self.text,
        )
        self.assertEqual(
            self.text.count(
                'selected["control_standalone_host_floor"] = authoritative['
            ),
            2,
        )
        self.assertIn(
            'PULP_CONTROL_BROKER_FLOOR=$control_broker_floor',
            self.text,
        )
        self.assertIn(
            'PULP_CONTROL_STANDALONE_HOST_FLOOR=$control_standalone_host_floor',
            self.text,
        )
        for step_name in (
            "Configure (CLI, no WebView on Linux)",
            "Prepare SDK build dir (Linux)",
            "Prepare SDK build dir (macOS)",
        ):
            workflow = yaml.safe_load(self.text)
            step = next(
                step
                for step in workflow["jobs"]["build-cli"]["steps"]
                if step.get("name") == step_name
            )
            self.assertEqual(
                step["env"]["RELEASE_TAG"],
                "${{ github.event_name == 'workflow_dispatch' && inputs.version || github.ref_name }}",
            )

    def test_release_path_gate_matches_inspector_sdk_flag(self) -> None:
        gate = RELEASE_PATH_PR_GATE.read_text(encoding="utf-8")
        self.assertIn(
            "-DPULP_ENABLE_INSPECTOR=ON",
            gate,
            "the PR-time release-path configure must match the tagged release "
            "inspector SDK flag.",
        )

    def test_sdk_archives_are_stamped_from_the_selected_prefix(self) -> None:
        unix_start = self.text.index("- name: Build SDK tarball (Unix)")
        windows_start = self.text.index("- name: Build SDK tarball (Windows)")
        verify_start = self.text.index(
            "- name: Verify release archive product matrix (Unix)"
        )
        unix_block = self.text[unix_start:windows_start]
        windows_block = self.text[windows_start:verify_start]
        self.assertIn('"$PULP_SDK_PROVENANCE_HELPER" stamp', unix_block)
        self.assertIn("$env:PULP_SDK_PROVENANCE_HELPER stamp", windows_block)
        self.assertIn("--prefix sdk-staging", self.text)
        self.assertIn("--build-dir build-sdk", self.text)

    def test_sdk_stamp_passes_release_tag_through_the_environment(self) -> None:
        unix_start = self.text.index("- name: Build SDK tarball (Unix)")
        windows_start = self.text.index("- name: Build SDK tarball (Windows)")
        verify_start = self.text.index(
            "- name: Verify release archive product matrix (Unix)"
        )
        unix_block = self.text[unix_start:windows_start]
        windows_block = self.text[windows_start:verify_start]
        self.assertIn('--release-tag "$RELEASE_TAG"', unix_block)
        self.assertNotIn('--release-tag "${{', unix_block)
        self.assertIn("$releaseTag = $env:RELEASE_TAG", windows_block)
        self.assertNotIn("$releaseTag = '${{", windows_block)

    def test_historical_source_substitution_skips_exact_tag_stamping(self) -> None:
        unix_start = self.text.index("- name: Build SDK tarball (Unix)")
        windows_start = self.text.index("- name: Build SDK tarball (Windows)")
        verify_start = self.text.index(
            "- name: Verify release archive product matrix (Unix)"
        )
        unix_block = self.text[unix_start:windows_start]
        windows_block = self.text[windows_start:verify_start]
        self.assertIn("SOURCE_REF: ${{ inputs.source_ref || '' }}", unix_block)
        self.assertIn('[ -z "$SOURCE_REF" ]', unix_block)
        self.assertIn("SOURCE_REF: ${{ inputs.source_ref || '' }}", windows_block)
        self.assertIn(
            "[string]::IsNullOrEmpty($env:SOURCE_REF)",
            windows_block,
        )

    def test_pre_floor_verifiers_do_not_receive_unknown_source_sha_flag(self) -> None:
        unix_start = self.text.index(
            "- name: Verify release archive product matrix (Unix)"
        )
        windows_start = self.text.index(
            "- name: Verify release archive product matrix (Windows)"
        )
        floor_start = self.text.index("- name: Record macOS release floor")
        unix_block = self.text[unix_start:windows_start]
        windows_block = self.text[windows_start:floor_start]
        self.assertIn(
            'PULP_RELEASE_CONTENT_VERIFIER" --help',
            unix_block,
        )
        self.assertIn("grep -q -- '--source-sha'", unix_block)
        self.assertIn('"${source_sha_args[@]}"', unix_block)
        self.assertIn(
            "PULP_RELEASE_CONTENT_VERIFIER --help",
            windows_block,
        )
        self.assertIn("$verifierHelp.Contains('--source-sha')", windows_block)
        self.assertIn("@sourceShaArgs", windows_block)

    def test_marker_era_source_substitution_is_rejected_before_build(self) -> None:
        self.assertIn("Reject marker-era source substitution", self.text)
        self.assertIn("sdk_provenance_floor", self.text)
        self.assertIn("cannot substitute source_ref", self.text)
        guard = self.text.index("- name: Reject marker-era source substitution")
        checkout = self.text.index("- uses: actions/checkout@v7", guard)
        self.assertLess(
            guard,
            checkout,
            "The marker-era source_ref guard must run before the selected ref "
            "can replace the working tree.",
        )
        guard_block = self.text[guard:checkout]
        self.assertIn("github.event.repository.default_branch", guard_block)
        self.assertIn("application/vnd.github.raw+json", guard_block)
        self.assertIn("authoritative-release-product-matrix.json", guard_block)


def profile_enforced_options() -> list[str]:
    """PULP_PROFILE_ENFORCED_OPTIONS as PulpProfiles.cmake declares it.

    Read from the module rather than copied, so a flag added to the profile
    is linted at every release site from the same commit.
    """
    text = PULP_PROFILES.read_text(encoding="utf-8")
    match = re.search(r"set\(PULP_PROFILE_ENFORCED_OPTIONS\s+([^)]*)\)", text)
    assert match, "PulpProfiles.cmake no longer declares PULP_PROFILE_ENFORCED_OPTIONS"
    options = match.group(1).split()
    assert options, "PULP_PROFILE_ENFORCED_OPTIONS is empty"
    return options


class EveryReleaseSiteConfiguresThroughTheProfile(unittest.TestCase):
    """Every configure that ships, or rehearses a shipping configure, passes
    -DPULP_PROFILE=release and spells none of the profile's enforced options
    by hand. A hand-picked copy at one site is how the five release sites
    disagreed with each other before the profile existed; the enforced list
    is read out of PulpProfiles.cmake so a newly governed option is linted
    here without a second edit."""

    # Whole-file sites: every `cmake -S` in them is a release configure.
    WHOLE_FILE_SITES = {
        "release-cli.yml": RELEASE_CLI,
        "sign-and-release.yml": SIGN_AND_RELEASE,
        "release-dry-run.yml": RELEASE_DRY_RUN,
        "install-consumer-smoke.yml": INSTALL_CONSUMER_SMOKE,
        "control-shipping-native.yml": CONTROL_SHIPPING_NATIVE,
        "release-cli-local.sh": RELEASE_CLI_LOCAL,
        "intel-vm-cross-build.sh": INTEL_VM_CROSS_BUILD,
    }
    # release-path-pr-gate.yml also runs development probes in the same job, so
    # only its release configure step is held to the profile.
    PR_GATE_RELEASE_STEP = "Configure (CLI, no WebView on Linux, GPU required)"
    PR_GATE_DEV_PROBE_STEP = "Build mixed Skia/Dawn/V8 provider probe"

    @staticmethod
    def _step_run(text: str, step_name: str) -> str:
        pattern = re.compile(
            r"- name: " + re.escape(step_name) + r"\n(.*?)(?=\n      - name: |\Z)",
            re.DOTALL,
        )
        match = pattern.search(text)
        assert match, f"could not locate `{step_name}` step"
        return match.group(1)

    def _sites(self) -> dict[str, str]:
        sites = {
            name: path.read_text(encoding="utf-8")
            for name, path in self.WHOLE_FILE_SITES.items()
        }
        gate = RELEASE_PATH_PR_GATE.read_text(encoding="utf-8")
        sites["release-path-pr-gate.yml#" + self.PR_GATE_RELEASE_STEP] = self._step_run(
            gate, self.PR_GATE_RELEASE_STEP
        )
        return sites

    def test_the_enforced_list_is_read_from_the_module(self) -> None:
        options = profile_enforced_options()
        for option in ("PULP_BUILD_TESTS", "PULP_BUILD_EXAMPLES",
                       "PULP_ENABLE_AUDIO_PROBES", "PULP_DEV_BRIDGE_EXEC",
                       "PULP_DEV_BUILD"):
            self.assertIn(option, options)

    def test_every_release_site_passes_the_profile(self) -> None:
        for name, text in self._sites().items():
            with self.subTest(site=name):
                # assertTrue, not assertIn: the latter prints the whole file.
                self.assertTrue(
                    "-DPULP_PROFILE=release" in text,
                    f"{name} must configure through -DPULP_PROFILE=release "
                    "(tools/cmake/PulpProfiles.cmake) instead of hand-picking "
                    "the shipped option set.",
                )

    def test_no_release_site_spells_an_enforced_option_by_hand(self) -> None:
        options = profile_enforced_options()
        for name, text in self._sites().items():
            for option in options:
                with self.subTest(site=name, option=option):
                    self.assertFalse(
                        f"-D{option}=" in text,
                        f"{name} passes {option} by hand; PULP_PROFILE=release "
                        "owns it, and a copy here would drift from "
                        "PulpProfiles.cmake.",
                    )

    def test_the_pr_gate_dev_probe_leaves_the_release_profile(self) -> None:
        # The V8 provider probe reconfigures the gate's release build dir with
        # the examples tree ON. A cached PULP_PROFILE=release refuses that, so
        # the probe must switch the dir back to the dev profile explicitly.
        gate = RELEASE_PATH_PR_GATE.read_text(encoding="utf-8")
        probe = self._step_run(gate, self.PR_GATE_DEV_PROBE_STEP)
        self.assertIn("-DPULP_PROFILE=dev", probe)
        self.assertIn("-DPULP_BUILD_EXAMPLES=ON", probe)


class BuildWorkflowReleaseGate(unittest.TestCase):
    """build.yml release-path PR gate must match release-cli.yml invariants."""

    def setUp(self) -> None:
        self.assertTrue(
            BUILD_WORKFLOW.exists(),
            f"missing workflow file: {BUILD_WORKFLOW}",
        )
        self.text = BUILD_WORKFLOW.read_text()

    def _find_step_run(self, step_name: str) -> str:
        pattern = re.compile(
            rf"-\s*name:\s*{re.escape(step_name)}\s*\n"
            r"(?:(?!\n\s*-\s*name:).)*?"
            r"\s*run:\s*(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        self.assertIsNotNone(match, f"could not locate `{step_name}` step")
        return match.group(1)

    def test_windows_release_gate_checks_view_core_archive(self) -> None:
        self.assertIn("sdk-staging/lib/pulp-view.lib", self.text)
        self.assertIn("sdk-staging/lib/pulp-view-core.lib", self.text)
        # The PR-time gate must scan the same two archives as the tag-time
        # gate in release-cli.yml, or the two drift (the WebView/view-core
        # split updated only the product matrix and broke every release at
        # tag time while this gate stayed green).
        self.assertIn("sdk-staging/lib/pulp-view-webview.lib", self.text)
        self.assertNotIn(
            "Path(r'sdk-staging/lib/pulp-view.lib').read_bytes(); "
            "assert b'WebViewPanel'",
            self.text,
        )

    def test_windows_release_gate_configures_through_the_release_profile(self) -> None:
        run_block = self._find_step_run("Configure (matches release-cli.yml)")
        self.assertIn("-DPULP_PROFILE=release", run_block)
        self.assertNotIn("-DPULP_ENABLE_AUDIO_PROBES=OFF", run_block)
        self.assertNotIn("-DPULP_BUILD_TESTS=OFF", run_block)

    def test_windows_release_gate_keeps_scene3d_off_without_gpu_assets(self) -> None:
        run_block = self._find_step_run("Configure (matches release-cli.yml)")
        self.assertIn("-DPULP_ENABLE_SCENE3D=OFF", run_block)

    def test_windows_release_gate_ships_inspector_sdk(self) -> None:
        run_block = self._find_step_run("Configure (matches release-cli.yml)")
        self.assertIn("-DPULP_ENABLE_INSPECTOR=ON", run_block)


class SdkSymbolGateBehavior(unittest.TestCase):
    """Execute the ACTUAL SDK symbol gates against fabricated sdk trees.

    The symbol asserts are inline snippets that historically only ran on
    tag push, so a refactor moving a symbol between archives could not be
    caught until a release was already building on an already-minted tag
    (first casualty: v0.809.0, after the WebView/view-core split). These
    tests extract the real snippet text from the workflow files — never a
    copy of the logic, which would drift — and prove BOTH directions:
    layouts that must pass (current split layout, pre-split backfill with
    no webview archive at all) and regressions that must fail (symbols in
    neither archive, the GPU-lane assert satisfied from the wrong
    archive). A gate that cannot fail is worse than a stale one.
    """

    WV = b"WebViewPanel"
    FE = b"make_webview_embedded_resource_fetcher"
    GPU = b"MacGpuWindowHost"

    @staticmethod
    def _unix_gate_snippet() -> str:
        text = RELEASE_CLI.read_text()
        match = re.search(
            r"python3 - <<'PY'\n(.*?)\n\s*PY\n",
            text[text.index("Build SDK tarball (Unix)"):],
            re.DOTALL,
        )
        assert match, "could not extract the Unix SDK symbol gate heredoc"
        return textwrap.dedent(match.group(1))

    @staticmethod
    def _windows_gate_snippet(workflow: Path, step_name: str) -> str:
        text = workflow.read_text()
        match = re.search(
            r'python -c "(.*?)"\n',
            text[text.index(step_name):],
            re.DOTALL,
        )
        assert match, f"could not extract the Windows SDK symbol gate from {workflow.name}"
        return match.group(1)

    def _run_gate(
        self,
        snippet: str,
        *,
        unix: bool,
        core: bytes,
        webview: bytes | None,
        platform: str = "darwin-arm64",
    ) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory() as tmp:
            lib = Path(tmp) / "sdk-staging" / "lib"
            lib.mkdir(parents=True)
            core_name = "libpulp-view-core.a" if unix else "pulp-view-core.lib"
            webview_name = (
                "libpulp-view-webview.a" if unix else "pulp-view-webview.lib"
            )
            (lib / core_name).write_bytes(core)
            if webview is not None:
                (lib / webview_name).write_bytes(webview)
            env = dict(os.environ, MATRIX_PLATFORM=platform)
            if unix:
                cmd = [sys.executable, "-"]
                return subprocess.run(
                    cmd, input=snippet, cwd=tmp, env=env,
                    capture_output=True, text=True,
                )
            return subprocess.run(
                [sys.executable, "-c", snippet], cwd=tmp, env=env,
                capture_output=True, text=True,
            )

    def assert_gate(self, expect_pass: bool, proc: subprocess.CompletedProcess,
                    label: str) -> None:
        if expect_pass:
            self.assertEqual(
                proc.returncode, 0,
                f"{label}: expected PASS, got rc={proc.returncode}: {proc.stderr}",
            )
        else:
            self.assertNotEqual(
                proc.returncode, 0, f"{label}: expected FAIL but gate passed"
            )
            self.assertIn("AssertionError", proc.stderr, label)

    def test_unix_gate_passes_current_split_layout(self) -> None:
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=self.GPU, webview=self.WV + self.FE
        )
        self.assert_gate(True, proc, "post-split darwin")

    def test_unix_gate_passes_pre_split_backfill(self) -> None:
        # Old-tag backfills predate the webview archive entirely; the
        # `.exists()` conditional is load-bearing — a hard existence check
        # would break every historical backfill.
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=self.WV + self.FE + self.GPU,
            webview=None, platform="darwin-x64",
        )
        self.assert_gate(True, proc, "pre-split backfill darwin")

    def test_unix_gate_fails_when_webview_symbol_in_neither_archive(self) -> None:
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=self.GPU, webview=self.FE
        )
        self.assert_gate(False, proc, "WebViewPanel in neither archive")

    def test_unix_gate_fails_when_fetcher_symbol_in_neither_archive(self) -> None:
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=self.GPU, webview=self.WV
        )
        self.assert_gate(False, proc, "fetcher in neither archive")

    def test_unix_gate_fails_without_webview_archive_or_core_symbols(self) -> None:
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(snippet, unix=True, core=self.GPU, webview=None)
        self.assert_gate(False, proc, "no webview archive, none in core")

    def test_unix_gate_gpu_assert_not_satisfiable_from_webview_archive(self) -> None:
        # The GPU-lane assert must keep reading view-core alone: the GPU
        # window host belongs in the native archive, and a scan over the
        # concatenation would let it drift into the WebView archive unseen.
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=b"",
            webview=self.WV + self.FE + self.GPU,
        )
        self.assert_gate(False, proc, "MacGpuWindowHost only in view-webview")

    def test_unix_gate_linux_skips_gpu_assert_but_needs_webview(self) -> None:
        snippet = self._unix_gate_snippet()
        proc = self._run_gate(
            snippet, unix=True, core=b"", webview=self.WV + self.FE,
            platform="linux-x64",
        )
        self.assert_gate(True, proc, "linux post-split")
        proc = self._run_gate(
            snippet, unix=True, core=b"", webview=b"", platform="linux-x64"
        )
        self.assert_gate(False, proc, "linux missing webview symbols")

    def test_windows_gates_pass_split_and_backfill_fail_regression(self) -> None:
        # release-cli.yml (tag time) and build.yml (PR time) each carry a
        # Windows one-liner; both must accept either archive layout and
        # both must still fail when the symbols are genuinely absent.
        for workflow, step in (
            (RELEASE_CLI, "Build SDK tarball (Windows)"),
            (BUILD_WORKFLOW, "Verify installed SDK keeps WebView symbols"),
        ):
            snippet = self._windows_gate_snippet(workflow, step)
            label = f"{workflow.name} windows gate"
            proc = self._run_gate(
                snippet, unix=False, core=b"", webview=self.WV + self.FE
            )
            self.assert_gate(True, proc, f"{label}: post-split")
            proc = self._run_gate(
                snippet, unix=False, core=self.WV + self.FE, webview=None
            )
            self.assert_gate(True, proc, f"{label}: pre-split backfill")
            proc = self._run_gate(
                snippet, unix=False, core=b"", webview=self.FE
            )
            self.assert_gate(False, proc, f"{label}: WebViewPanel absent")
            proc = self._run_gate(snippet, unix=False, core=b"", webview=None)
            self.assert_gate(False, proc, f"{label}: no webview archive")


class ReleasePathPrGateMacosRouting(unittest.TestCase):
    """release-path-pr-gate.yml must have a release-priority-safe selector."""

    def setUp(self) -> None:
        self.assertTrue(
            RELEASE_PATH_PR_GATE.exists(),
            f"missing workflow file: {RELEASE_PATH_PR_GATE}",
        )
        self.text = RELEASE_PATH_PR_GATE.read_text()

    def test_darwin_leg_uses_release_macos_runner_resolver(self) -> None:
        self.assertIn("resolve-macos-runner:", self.text)
        self.assertIn("PULP_RELEASE_PR_GATE_MACOS_RUNS_ON_JSON", self.text)
        self.assertIn("PULP_RELEASE_MACOS_RUNS_ON_JSON", self.text)
        self.assertLess(
            self.text.index("PULP_RELEASE_PR_GATE_MACOS_RUNS_ON_JSON"),
            self.text.index("PULP_RELEASE_MACOS_RUNS_ON_JSON"),
            "the PR-gate-specific selector must win before the legacy shared fallback",
        )
        self.assertIn("needs: [classify, resolve-macos-runner]", self.text)
        self.assertIn(
            "matrix.os == 'macos-15' && fromJSON(needs.resolve-macos-runner.outputs.runs_on_json) || matrix.os",
            self.text,
        )

    def _run_resolve_step(self, **env: str) -> dict[str, str]:
        step = next(s for s in yaml.safe_load(self.text)["jobs"]["resolve-macos-runner"]["steps"]
                    if s.get("id") == "resolve")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            out.touch()
            base = {k: v for k, v in os.environ.items()
                    if k in ("PATH", "HOME", "LANG", "TMPDIR")}
            base.update({"GITHUB_OUTPUT": str(out), "GITHUB_REPOSITORY": "Generous-Corp/pulp"})
            base.update(env)
            subprocess.run(["bash", "-c", step["run"]], cwd=REPO_ROOT, env=base,
                           check=True, capture_output=True, text=True, encoding="utf-8")
            return dict(line.split("=", 1) for line in out.read_text(encoding="utf-8").splitlines())

    def test_fork_pr_never_reaches_a_self_hosted_selector(self) -> None:
        persistent = '["self-hosted","macOS","ARM64","pulp-build","pulp-build-vm"]'
        isolated = '["self-hosted","macOS","ARM64","pulp-release-pr-gate"]'
        chain = {"RELEASE_JSON": persistent, "LOCAL_JSON": persistent,
                 "NAMESPACE_JSON": '"nscloud-macos"'}

        # Fork: hosted macos-15 whatever the variables say, the self-hosted
        # PR-gate selector included, and with every variable unset.
        for extra in ({"PR_GATE_JSON": isolated}, {}):
            for head in ("someone/pulp", ""):
                with self.subTest(extra=extra, head=head):
                    out = self._run_resolve_step(GITHUB_EVENT_NAME="pull_request",
                                                 PR_HEAD_REPO=head, **chain, **extra)
                    self.assertEqual(json.loads(out["runs_on_json"]), ["macos-15"])
        out = self._run_resolve_step(GITHUB_EVENT_NAME="pull_request", PR_HEAD_REPO="someone/pulp")
        self.assertEqual(json.loads(out["runs_on_json"]), ["macos-15"])
        # Same-repo PR and queue batch: the chain is unchanged.
        for event, head in (("pull_request", "Generous-Corp/pulp"), ("merge_group", "")):
            with self.subTest(event=event):
                out = self._run_resolve_step(GITHUB_EVENT_NAME=event, PR_HEAD_REPO=head, **chain)
                self.assertEqual(out["runs_on_json"], persistent)
                out = self._run_resolve_step(GITHUB_EVENT_NAME=event, PR_HEAD_REPO=head,
                                             PR_GATE_JSON=isolated, **chain)
                self.assertEqual(out["runs_on_json"], isolated)

    def test_checkout_does_not_require_git_lfs(self) -> None:
        self.assertIn("lfs: false", self.text)
        self.assertNotIn("lfs: true", self.text)

    def test_native_release_path_requires_provider_capability_and_receipt_probe(self) -> None:
        self.assertIn("Verify m153+ provider capabilities and extracted receipt", self.text)
        self.assertIn("tools/scripts/verify_skia_m153_capabilities.py", self.text)
        self.assertIn("--skia-dir external/skia-build", self.text)
        self.assertIn("matrix.platform == 'darwin-arm64' || matrix.platform == 'linux-x64'", self.text)

    def test_release_path_builds_bind_to_the_verified_checkout_provider(self) -> None:
        configures = self.text.count("cmake -S . -B")
        self.assertGreaterEqual(configures, 3)
        self.assertEqual(
            self.text.count('-DSKIA_DIR="$PWD/external/skia-build"'),
            configures,
            "every release-path configure call must consume the provider that "
            "the preceding receipt/capability step verified",
        )

    def test_darwin_leg_runs_js_engine_suite_against_sealed_v8(self) -> None:
        workflow = yaml.safe_load(self.text)
        steps = [
            step for step in workflow["jobs"]["release-build"]["steps"]
            if step.get("name") == "Run [js_engine] suite against the sealed V8"
        ]
        self.assertEqual(len(steps), 1)
        step = steps[0]
        self.assertEqual(step.get("if"), "matrix.platform == 'darwin-arm64'")
        run = step["run"]
        self.assertIn("-DPULP_JS_ENGINE=v8", run)
        self.assertIn("-DPULP_BUILD_TESTS=ON", run)
        self.assertIn("--target pulp-test-group-script-view", run)
        self.assertIn('"$carrier" "[js_engine]"', run)
        self.assertIn("grep -qi \"skipped\"", run)
        names = [s.get("name") for s in workflow["jobs"]["release-build"]["steps"]]
        self.assertLess(
            names.index("Fetch sealed V8 provider (mixed-provider gate)"),
            names.index("Run [js_engine] suite against the sealed V8"),
        )

    def test_darwin_leg_requires_mixed_provider_render_proof(self) -> None:
        workflow = yaml.safe_load(self.text)
        fetch_steps = [
            step for step in workflow["jobs"]["release-build"]["steps"]
            if step.get("name") == "Fetch sealed V8 provider (mixed-provider gate)"
        ]
        self.assertEqual(len(fetch_steps), 1)
        fetch_step = fetch_steps[0]
        self.assertEqual(
            fetch_step["run"],
            "python3 tools/scripts/fetch_v8_for_release.py darwin-arm64",
        )
        self.assertEqual(fetch_step.get("env"), {"GH_TOKEN": "${{ github.token }}"})
        self.assertIn("-DPULP_JS_ENGINE=v8", self.text)
        self.assertIn("-DPULP_VALIDATE_V8_PROVIDER_STRICT=ON", self.text)
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build --config Release",
            self.text,
        )
        self.assertIn("provider_identity_test.cmake", self.text)
        self.assertIn("matrix.platform == 'darwin-arm64'", self.text)
        dependencies = (REPO_ROOT / "tools/cmake/PulpDependencies.cmake").read_text(encoding="utf-8")
        match = re.search(
            r"# three\.js .*?\n(?P<body>if\(PULP_ENABLE_THREEJS_RUNTIME\).*?\nendif\(\))",
            dependencies,
            re.DOTALL,
        )
        self.assertIsNotNone(match, "could not isolate the three.js runtime guard")
        guard = match.group("body")
        self.assertIn("PULP_THREEJS_RUNTIME_DIR", guard)
        self.assertIn("FetchContent_MakeAvailable(threejs)", guard)
        self.assertIn("PULP_THREEJS_RUNTIME_FILES", guard)


class ReleaseCliDualBinaryPackaging(unittest.TestCase):
    """release-cli.yml must keep `pulp` and `pulp-cpp` bundled and smoked.

    The Rust CLI delegates several C++-owned subcommands to `pulp-cpp`.
    A release archive that contains only `pulp` can pass a basic CLI smoke
    test but fail later when a user runs a delegated command.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = RELEASE_CLI.read_text(encoding="utf-8")

    def _find_step_run(self, step_name: str) -> str:
        pattern = re.compile(
            rf"-\s*name:\s*{re.escape(step_name)}\s*\n"
            r"(?:(?!\n\s*-\s*name:).)*?"
            r"\s*run:\s*(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        self.assertIsNotNone(match, f"could not locate `{step_name}` step")
        return match.group(1)

    def test_unix_package_step_bundles_cpp_delegate(self) -> None:
        run_block = unix_package_source(self)
        self.assertIn('"$PULP_RELEASE_PACKAGER"', run_block)
        self.assertRegex(run_block, r"--binary\s+build/pulp")
        self.assertRegex(run_block, r"--cpp-binary\s+build/tools/cli/pulp-cpp")
        self.assertRegex(run_block, r"--mcp-binary\s+build/tools/mcp/pulp-mcp")
        self.assertRegex(
            run_block,
            r"--import-design-binary\s+build/tools/import-design/pulp-import-design")
        self.assertRegex(
            run_block,
            r"--import-design-runtime-dir\s+build/tools/import-design/browser_capture-v1")
        self.assertRegex(
            run_block,
            r"--import-design-illustrator-helper\s+build/tools/import-design/illustrator_to_svg\.py")
        self.assertRegex(
            run_block,
            r"--import-design-contract\s+build/tools/import-design/jsx-runtime/materialized_binding_contract\.mjs")
        self.assertRegex(
            run_block,
            r"--import-design-source-emitter\s+build/tools/import-design/jsx-runtime/materialized_source_emitter\.mjs")
        self.assertRegex(
            run_block,
            r"--import-design-ids-map\s+build/tools/import-design/jsx-runtime/materialized_ids_map\.mjs")
        self.assertIn(
            "test -f build/tools/import-design/jsx-runtime/materialized_binding_contract.mjs",
            run_block,
        )
        self.assertIn(
            "test -f build/tools/import-design/jsx-runtime/materialized_source_emitter.mjs",
            run_block,
        )
        self.assertIn(
            "test -f build/tools/import-design/jsx-runtime/materialized_ids_map.mjs",
            run_block,
        )
        self.assertIn("[ -x build/tools/import-design/pulp-import-design ]", run_block)
        self.assertIn('"${import_design_args[@]}"', run_block)
        self.assertIn('bash "$PULP_RELEASE_PACKAGE_SCRIPT" "${{ matrix.platform }}"', run_block)
        self.assertIn('--out "pulp-${platform}.tar.gz"', run_block)

    def test_unix_strip_treats_import_design_as_versioned_payload(self) -> None:
        step_start = self.text.index("- name: Strip binaries (Unix)")
        step_end = self.text.index("- name: Install Linux rpath helper")
        step_block = self.text[step_start:step_end]
        run_block = self._find_step_run("Strip binaries (Unix)")
        self.assertIn(
            "shell: bash",
            step_block,
            "The Ubuntu container defaults to sh, which cannot parse Bash arrays.",
        )
        self.assertIn(
            "release_bins=(build/pulp build/tools/cli/pulp-cpp "
            "build/tools/mcp/pulp-mcp)",
            run_block,
        )
        self.assertIn(
            "[ -f build/tools/import-design/pulp-import-design ]",
            run_block,
        )
        self.assertIn(
            "release_bins+=(build/tools/import-design/pulp-import-design)",
            run_block,
        )
        self.assertIn('for bin in "${release_bins[@]}"', run_block)

    def test_windows_package_step_bundles_cpp_delegate(self) -> None:
        run_block = self._find_step_run("Package CLI (Windows)")
        self.assertIn("$env:PULP_RELEASE_PACKAGER", run_block)
        self.assertRegex(run_block, r"--binary\s+build/pulp\.exe")
        self.assertRegex(run_block, r"--cpp-binary\s+build/tools/cli/Release/pulp-cpp\.exe")
        self.assertRegex(run_block, r"--mcp-binary\s+build/tools/mcp/Release/pulp-mcp\.exe")
        self.assertRegex(
            run_block,
            r"'--import-design-binary',\s*"
            r"'build/tools/import-design/Release/pulp-import-design\.exe'")
        self.assertRegex(
            run_block,
            r"'--import-design-runtime-dir',\s*"
            r"'build/tools/import-design/Release/browser_capture-v1'")
        self.assertRegex(
            run_block,
            r"'--import-design-illustrator-helper',\s*"
            r"'build/tools/import-design/Release/illustrator_to_svg\.py'")
        self.assertRegex(
            run_block,
            r"'--import-design-contract',\s*"
            r"'build/tools/import-design/Release/jsx-runtime/materialized_binding_contract\.mjs'")
        self.assertRegex(
            run_block,
            r"'--import-design-source-emitter',\s*"
            r"'build/tools/import-design/Release/jsx-runtime/materialized_source_emitter\.mjs'")
        self.assertRegex(
            run_block,
            r"'--import-design-ids-map',\s*"
            r"'build/tools/import-design/Release/jsx-runtime/materialized_ids_map\.mjs'")
        self.assertIn(
            "materialized_binding_contract.mjs",
            run_block,
        )
        self.assertIn(
            "Test-Path build/tools/import-design/Release/pulp-import-design.exe",
            run_block,
        )
        self.assertIn("@importDesignArgs", run_block)
        self.assertRegex(run_block, r"--out\s+pulp-\$\{\{\s*matrix\.platform\s*\}\}\.zip")

    def test_dry_run_package_step_uses_versioned_browser_runtime(self) -> None:
        # The dry-run packages through the shared script (its arguments live
        # there) and verifies the packaged binaries in its own steps.
        dry_run = RELEASE_DRY_RUN.read_text(encoding="utf-8")
        self.assertIn("bash tools/ci/release_package_cli.sh", dry_run)
        dry_run += (REPO_ROOT / "tools/ci/release_package_cli.sh").read_text(encoding="utf-8")
        self.assertRegex(
            dry_run,
            r"--import-design-runtime-dir\s+build/tools/import-design/browser_capture-v1")
        self.assertRegex(
            dry_run,
            r"--import-design-contract\s+build/tools/import-design/jsx-runtime/materialized_binding_contract\.mjs")

    def test_dry_run_packages_and_verifies_control_broker(self) -> None:
        # The dry-run packages through the shared script (its arguments live
        # there) and verifies the packaged binaries in its own steps.
        dry_run = RELEASE_DRY_RUN.read_text(encoding="utf-8")
        self.assertIn("bash tools/ci/release_package_cli.sh", dry_run)
        dry_run += (REPO_ROOT / "tools/ci/release_package_cli.sh").read_text(encoding="utf-8")
        self.assertRegex(
            dry_run,
            r"--control-broker-binary\s+build/inspect/pulp-control-broker",
        )
        self.assertIn('test -x "$BROKER"', dry_run)
        self.assertIn('lipo -archs "$BROKER"', dry_run)
        self.assertIn('codesign --verify --strict "$BROKER"', dry_run)
        self.assertRegex(
            dry_run,
            r"--control-standalone-host-binary\s+build/inspect/pulp-control-standalone-host",
        )
        self.assertRegex(
            dry_run,
            r"--control-standalone-manifest\s+build/inspect/"
            r"pulp-control-standalone-host\.inspector-capabilities\.json",
        )
        self.assertIn('test -x "$CONTROL_HOST"', dry_run)
        self.assertIn('test -s "$CONTROL_MANIFEST"', dry_run)

    def test_unix_preswap_backfills_alias_cpp_cli_to_primary_binary(self) -> None:
        run_block = self._find_step_run("Normalize CLI binary layout (Unix)")
        self.assertIn("[ ! -e build/pulp ]", run_block)
        self.assertIn("[ -x build/tools/cli/pulp-cpp ]", run_block)
        self.assertIn("cp -p build/tools/cli/pulp-cpp build/pulp", run_block)
        self.assertIn("test -x build/pulp", run_block)

    def test_windows_preswap_backfills_alias_cpp_cli_to_primary_binary(self) -> None:
        run_block = self._find_step_run("Normalize CLI binary layout (Windows)")
        self.assertIn("$primary = 'build/pulp.exe'", run_block)
        self.assertIn("$cpp = 'build/tools/cli/Release/pulp-cpp.exe'", run_block)
        self.assertIn("Copy-Item -Path $cpp -Destination $primary", run_block)
        self.assertIn("Primary CLI binary missing after normalization", run_block)

    def test_unix_smoke_step_exercises_all_cli_binaries(self) -> None:
        run_block = self._find_step_run(
            "Smoke CLI, delegates, MCP, and import-design runtime (Unix)"
        )
        self.assertIn("CLI_ARTIFACTS=(pulp pulp-cpp pulp-mcp)", run_block)
        self.assertIn(
            "CLI_ARTIFACTS+=(pulp-control-standalone-host)", run_block
        )
        self.assertIn(
            "pulp-control-standalone-host.inspector-capabilities.json", run_block
        )
        self.assertIn("subprocess.TimeoutExpired", run_block)
        self.assertIn("stdin=subprocess.DEVNULL", run_block)
        self.assertIn("standalone host ignored termination", run_block)
        self.assertIn("standalone host exited before bootstrap", run_block)
        self.assertIn("return_code != 65", run_block)
        self.assertIn("CLI_ARTIFACTS+=(pulp-import-design)", run_block)
        self.assertIn('for ART in "${CLI_ARTIFACTS[@]}"', run_block)
        self.assertIn('pulp-mcp) echo "--version"', run_block)
        self.assertIn('pulp-import-design) echo "--help"', run_block)
        self.assertIn("browser_capture/capture.mjs", run_block)
        self.assertIn("pulp import-design --help", run_block)
        self.assertIn('"$BIN" $CMD', run_block)
        self.assertIn("Library not loaded", run_block)
        self.assertIn("cannot open shared object", run_block)

    def _run_standalone_host_smoke(self, program: str) -> subprocess.CompletedProcess[str]:
        run_block = self._find_step_run(
            "Smoke CLI, delegates, MCP, and import-design runtime (Unix)"
        )
        match = re.search(
            r"python3 - \"\$BIN\" /tmp/\$ART-smoke\.out /tmp/\$ART-smoke\.err "
            r"<<'PY'\n(?P<script>.*?)\n\s*PY",
            run_block,
            re.DOTALL,
        )
        self.assertIsNotNone(match, "standalone-host smoke helper was not found")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            binary = root / "host"
            binary.write_text(program, encoding="utf-8")
            binary.chmod(0o755)
            return subprocess.run(
                [
                    sys.executable,
                    "-",
                    str(binary),
                    str(root / "stdout"),
                    str(root / "stderr"),
                ],
                input=textwrap.dedent(match.group("script")),
                text=True,
                capture_output=True,
                timeout=12,
                check=False,
            )

    def test_unix_standalone_host_smoke_accepts_bounded_dormant_host(self) -> None:
        result = self._run_standalone_host_smoke(
            "#!/bin/sh\ntrap 'exit 0' TERM\nwhile :; do sleep 1; done\n"
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_unix_standalone_host_smoke_accepts_bootstrap_rejection(self) -> None:
        result = self._run_standalone_host_smoke("#!/bin/sh\nexit 65\n")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_unix_standalone_host_smoke_rejects_unexpected_early_exit(self) -> None:
        result = self._run_standalone_host_smoke("#!/bin/sh\nexit 64\n")
        self.assertEqual(result.returncode, 64, result.stderr)

    def test_unix_standalone_host_smoke_rejects_early_success(self) -> None:
        result = self._run_standalone_host_smoke("#!/bin/sh\nexit 0\n")
        self.assertNotEqual(result.returncode, 0, result.stderr)

    def test_windows_smoke_step_exercises_all_cli_binaries(self) -> None:
        run_block = self._find_step_run(
            "Smoke CLI, delegates, MCP, and import-design runtime (Windows)"
        )
        self.assertIn('"pulp.exe"      = "help"', run_block)
        self.assertIn('"pulp-cpp.exe"  = "help"', run_block)
        self.assertIn('"pulp-mcp.exe"  = "--version"', run_block)
        self.assertIn(
            '$artCmd["pulp-import-design.exe"] = "--help"', run_block
        )
        self.assertIn("browser_capture\\capture.mjs", run_block)
        self.assertIn("import-design --help", run_block)
        self.assertIn("-ArgumentList $cmd", run_block)
        self.assertIn("DLL was not found", run_block)
        self.assertIn("missing.*\\.dll", run_block)


class ReleaseCliBackfillOverlay(unittest.TestCase):
    """Backfill overlays must not import current source lists into old tags."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = RELEASE_CLI.read_text(encoding="utf-8")

    def _find_step_block(self, step_name: str) -> str:
        pattern = re.compile(
            rf"-\s*name:\s*{re.escape(step_name)}\s*\n"
            r"(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        self.assertIsNotNone(match, f"could not locate `{step_name}` step")
        return match.group(0)

    def _find_step_run(self, step_name: str) -> str:
        pattern = re.compile(
            rf"-\s*name:\s*{re.escape(step_name)}\s*\n"
            r"(?:(?!\n\s*-\s*name:).)*?"
            r"\s*run:\s*(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        self.assertIsNotNone(match, f"could not locate `{step_name}` step")
        return match.group(1)

    def test_backfill_overlay_runs_for_version_tag_checkout(self) -> None:
        step_block = self._find_step_block(
            "Overlay latest release-pipeline files (workflow_dispatch backfill)"
        )
        condition = step_block.split("run:", 1)[0]
        self.assertIn("github.event_name == 'workflow_dispatch'", condition)
        self.assertIn("inputs.source_ref == ''", condition)
        self.assertNotIn(
            "inputs.source_ref != ''",
            condition,
            "Normal manual backfills leave source_ref blank and check out "
            "inputs.version. The overlay must run in that path because the "
            "checked-out tag can predate the release-pipeline fixes.",
        )

    def test_private_node_runtime_is_optional_for_historical_backfills(self) -> None:
        prepare = self._find_step_block(
            "Prepare pinned Node runtime for design import"
        )
        self.assertIn(
            "hashFiles('tools/scripts/prepare_node_runtime.py') != ''", prepare
        )
        unix_package = unix_package_source(self)
        windows_package = self._find_step_run("Package CLI (Windows)")
        self.assertIn('${PULP_NODE_RUNTIME_EXECUTABLE:-}', unix_package)
        self.assertIn("if ($env:PULP_NODE_RUNTIME_EXECUTABLE)", windows_package)

    def test_marker_era_backfill_refuses_current_main_source_overlays(self) -> None:
        step_block = self._find_step_block(
            "Overlay latest release-pipeline files (workflow_dispatch backfill)"
        )
        run_block = self._find_step_run(
            "Overlay latest release-pipeline files (workflow_dispatch backfill)"
        )
        self.assertIn("sdk_provenance_floor", run_block)
        self.assertIn("refusing current-main source overlays", run_block)
        self.assertIn("RELEASE_VERSION: ${{ inputs.version }}", step_block)
        self.assertNotIn("release_version='${{ inputs.version }}'", run_block)
        self.assertNotIn("${repo}", run_block)
        self.assertIn(
            'curl -fsSL "$matrix_url" -o "$matrix_file"',
            run_block,
        )
        self.assertIn(
            'release_era="$(python3 - "$RELEASE_VERSION" "$matrix_file"',
            run_block,
        )
        self.assertIn('if [[ "$release_era" == "marker-era" ]]', run_block)
        self.assertNotIn(
            'if curl -fsSL "$matrix_url" | python3',
            run_block,
            "Matrix download or parsing failures must abort instead of selecting "
            "the legacy overlay path.",
        )
        refusal = run_block.index("refusing current-main source overlays")
        first_overlay = run_block.index("tools/scripts/fetch_skia_for_release.py")
        self.assertLess(
            refusal,
            first_overlay,
            "The marker-era guard must run before any source file is overlaid.",
        )
    def test_linux_dependency_action_is_available_before_use(self) -> None:
        ensure_name = "Ensure shared Linux dependency action exists"
        install_name = "Install Linux dependencies"
        cleanup_name = "Remove materialized Linux dependency action"
        bootstrap_name = "Bootstrap dependencies"
        self.assertLess(
            self.text.index(f"- name: {ensure_name}"),
            self.text.index(f"- name: {install_name}"),
        )
        run_block = self._find_step_run(ensure_name)
        self.assertIn(
            ".github/actions/install-linux-build-deps/action.yml", run_block
        )
        self.assertIn("tools/ci/install_linux_build_deps.py", run_block)
        self.assertIn("tools/ci/linux_build_deps.json", run_block)
        self.assertNotIn("tools/ci/linux_build_deps_workflows.json", run_block)
        self.assertIn("workflow_sha='${{ github.workflow_sha }}'", run_block)
        self.assertIn("${repo}/${workflow_sha}/${path}", run_block)
        self.assertNotIn("${repo}/main/${path}", run_block)
        self.assertIn("pulp-release-created-linux-deps.txt", run_block)
        self.assertIn("printf '%s\\n' \"$path\"", run_block)
        self.assertLess(
            self.text.index(f"- name: {install_name}"),
            self.text.index(f"- name: {cleanup_name}"),
        )
        self.assertLess(
            self.text.index(f"- name: {cleanup_name}"),
            self.text.index(f"- name: {bootstrap_name}"),
        )
        cleanup_block = self._find_step_run(cleanup_name)
        self.assertIn("pulp-release-created-linux-deps.txt", cleanup_block)
        self.assertIn('grep -Fxq "$path" "$created_manifest"', cleanup_block)
        self.assertIn('rm -f -- "$path"', cleanup_block)

    def test_backfill_overlay_keeps_cli_cmake_source_list_from_tag(self) -> None:
        run_block = self._find_step_run(
            "Overlay latest release-pipeline files (workflow_dispatch backfill)"
        )
        loop_match = re.search(
            r"for path in\s+\\\n(?P<body>.*?)\n\s+; do",
            run_block,
            re.DOTALL,
        )
        self.assertIsNotNone(loop_match, "could not locate overlay file loop")
        overlay_paths = loop_match.group("body")
        self.assertIn("tools/scripts/fetch_skia_for_release.py", overlay_paths)
        self.assertIn("tools/scripts/package_cli.py", overlay_paths)
        self.assertIn("tools/scripts/release_artifact_contents.py", overlay_paths)
        self.assertIn("core/canvas/CMakeLists.txt", overlay_paths)
        self.assertIn("tools/deps/manifest.json", overlay_paths)
        self.assertNotIn(
            "tools/cli/CMakeLists.txt",
            overlay_paths,
            "Backfills must not wholesale-overlay tools/cli/CMakeLists.txt: "
            "main's add_executable() source list can reference .cpp files that "
            "do not exist in older tags.",
        )

    def test_backfill_patches_only_cli_fontconfig_tail_link(self) -> None:
        run_block = self._find_step_run(
            "Overlay latest release-pipeline files (workflow_dispatch backfill)"
        )
        self.assertIn('Path("tools/cli/CMakeLists.txt")', run_block)
        self.assertIn("target_link_libraries\\(pulp-cli PRIVATE", run_block)
        self.assertIn("_PULP_CLI_FONTCONFIG", run_block)
        self.assertIn("path.write_text(text", run_block)
        self.assertNotIn("package_analyzer_descriptors.cpp", run_block)

    def test_manual_dispatch_uses_current_verifier_and_stamper_with_selected_matrix(
        self,
    ) -> None:
        run_block = self._find_step_run(
            "Ensure release-content verifier helpers exist"
        )
        self.assertIn(
            "[ '${{ github.event_name }}' = 'workflow_dispatch' ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/scripts/release_artifact_contents.py ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/scripts/package_cli.py ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/scripts/sdk_provenance.py ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/scripts/sdk_capability_handoff.py ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/scripts/json_schema_lite.py ]",
            run_block,
        )
        self.assertIn(
            "[ \"$path\" = tools/cmake/PulpSdkProvenance.cmake ]",
            run_block,
        )
        self.assertIn("tools/scripts/release_product_matrix.json", run_block)
        self.assertIn(
            "Overlaying current backfill compatibility engine",
            run_block,
        )
        self.assertIn(
            'curl -fsSL "$url" -o "$compat_path"',
            run_block,
        )
        self.assertIn(
            'compat_path="$compat_dir/tools/scripts/package_cli.py"',
            run_block,
        )
        self.assertIn(
            'compat_dir="${RUNNER_TEMP:?}/pulp-release-backfill-helpers"',
            run_block,
        )
        self.assertIn(
            "tools/import-design/browser_capture/runtime_manifest.txt",
            run_block,
        )
        self.assertIn('if [ -f "$runtime_manifest" ]', run_block)
        self.assertIn(
            'cp tools/scripts/release_product_matrix.json',
            run_block,
        )
        self.assertIn(
            'for key, value in authoritative["platform_library_stems"].items()',
            run_block,
        )
        self.assertIn('if key in selected_platforms', run_block)
        self.assertIn(
            'selected["platform_library_stems"].setdefault(key, value)',
            run_block,
        )
        self.assertNotIn("selected = authoritative", run_block)

    def test_release_content_helper_shell_is_syntactically_valid(self) -> None:
        """Catch heredoc indentation that only fails on tagged Linux jobs."""
        workflow = yaml.safe_load(self.text)
        step = next(
            step
            for step in workflow["jobs"]["build-cli"]["steps"]
            if step.get("name")
            == "Ensure release-content verifier helpers exist"
        )
        result = subprocess.run(
            ["bash", "-n"],
            input=step["run"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(0, result.returncode, result.stderr)

    def test_manual_dispatch_compatibility_helpers_do_not_dirty_tracked_source(
        self,
    ) -> None:
        ensure_block = self._find_step_run(
            "Ensure release-content verifier helpers exist"
        )
        unix_stamp = self._find_step_run("Build SDK tarball (Unix)")
        windows_stamp = self._find_step_run("Build SDK tarball (Windows)")
        unix_verify = self._find_step_run(
            "Verify release archive product matrix (Unix)"
        )
        windows_verify = self._find_step_run(
            "Verify release archive product matrix (Windows)"
        )
        unix_package = unix_package_source(self)
        windows_package = self._find_step_run("Package CLI (Windows)")
        self.assertIn(
            'compat_dir="${RUNNER_TEMP:?}/pulp-release-backfill-helpers"',
            ensure_block,
        )
        self.assertNotIn("compat_dir=.release-backfill-helpers", ensure_block)
        self.assertIn("PULP_RELEASE_CONTENT_VERIFIER=", ensure_block)
        self.assertIn("PULP_SDK_PROVENANCE_HELPER=", ensure_block)
        self.assertIn("PULP_RELEASE_PACKAGER=", ensure_block)
        self.assertIn("PULP_SDK_PROVENANCE_CMAKE=", ensure_block)
        self.assertIn(
            "PULP_RELEASE_PACKAGER=$compat_dir/tools/scripts/package_cli.py",
            ensure_block,
        )
        self.assertIn('"$PULP_SDK_PROVENANCE_HELPER" stamp', unix_stamp)
        self.assertIn("$env:PULP_SDK_PROVENANCE_HELPER stamp", windows_stamp)
        self.assertIn('"$PULP_RELEASE_CONTENT_VERIFIER"', unix_verify)
        self.assertIn("$env:PULP_RELEASE_CONTENT_VERIFIER", windows_verify)
        self.assertIn('"$PULP_RELEASE_PACKAGER"', unix_package)
        self.assertIn("$env:PULP_RELEASE_PACKAGER", windows_package)
        self.assertIn(
            'install -m 0644 "$PULP_SDK_PROVENANCE_CMAKE"',
            unix_stamp,
        )
        self.assertIn(
            "Copy-Item -Force $env:PULP_SDK_PROVENANCE_CMAKE",
            windows_stamp,
        )
        self.assertLess(
            unix_stamp.index('install -m 0644 "$PULP_SDK_PROVENANCE_CMAKE"'),
            unix_stamp.index('"$PULP_SDK_PROVENANCE_HELPER" stamp'),
        )
        self.assertLess(
            windows_stamp.index(
                "Copy-Item -Force $env:PULP_SDK_PROVENANCE_CMAKE"
            ),
            windows_stamp.index("$env:PULP_SDK_PROVENANCE_HELPER stamp"),
        )
        self.assertLess(
            unix_stamp.index("resign_macos_release_tree.py sdk-staging"),
            unix_stamp.index('"$PULP_SDK_PROVENANCE_HELPER" stamp'),
        )

    def test_official_sdk_stamp_cannot_silently_skip_a_missing_helper(self) -> None:
        unix_block = self._find_step_run("Build SDK tarball (Unix)")
        windows_block = self._find_step_run("Build SDK tarball (Windows)")
        self.assertIn('if [ -z "$SOURCE_REF" ]; then', unix_block)
        self.assertNotIn("-f \"$PULP_SDK_PROVENANCE_HELPER\"", unix_block)
        self.assertIn(
            "if ([string]::IsNullOrEmpty($env:SOURCE_REF))",
            windows_block,
        )
        self.assertNotIn(
            "Test-Path $env:PULP_SDK_PROVENANCE_HELPER",
            windows_block,
        )


class SingleOwnerReleasePublication(unittest.TestCase):
    """release-cli.yml's `release` job must own publication END TO END.

    Publication used to be a handshake across three workflows: release-cli made a
    draft, sign-and-release polled 50 minutes for that draft to attach
    appcast.xml, and release-publish.yml flipped the draft only once BOTH legs
    reported success. That coupled the release to the slowest, least reliable leg
    — and 11 of 18 tags in 2026-07 never published, several of them with all six
    platform binaries built green.

    These tests pin the collapse so it cannot be reintroduced.
    """

    REQUIRED_RELEASE_ASSETS = [
        "appcast.xml",
        "pulp-darwin-arm64.tar.gz",
        "pulp-darwin-x64.tar.gz",
        "pulp-linux-arm64.tar.gz",
        "pulp-linux-x64.tar.gz",
        "pulp-windows-arm64.zip",
        "pulp-windows-x64.zip",
        "pulp-sdk-darwin-arm64.tar.gz",
        "pulp-sdk-darwin-x64.tar.gz",
        "pulp-sdk-linux-arm64.tar.gz",
        "pulp-sdk-linux-x64.tar.gz",
        "pulp-sdk-windows-arm64.tar.gz",
        "pulp-sdk-windows-x64.tar.gz",
    ]

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = RELEASE_CLI.read_text(encoding="utf-8")
        cls.workflow = yaml.safe_load(cls.text)

    def test_no_publish_coordinator_workflow_exists(self) -> None:
        self.assertFalse(
            RELEASE_PUBLISH.exists(),
            "release-publish.yml is back. Publication must live in release-cli's "
            "`release` job. A cross-workflow coordinator can only publish when "
            "EVERY leg it waits on succeeds, which makes the release only as "
            "reliable as its worst leg.",
        )

    def test_release_job_generates_the_appcast_itself(self) -> None:
        """The Sparkle feed must be written where the release is written.

        appcast.xml is a pure function of the tag name and the date — no
        enclosure, no signature, no dependency on a notarized artifact. Sourcing
        it from sign-and-release was the ONLY thing coupling publication to macOS
        signing, and that coupling is what let a notarization hiccup withhold a
        complete SDK release.
        """
        self.assertIn("name: Generate appcast.xml (Sparkle feed)", self.text)
        self.assertIn("artifacts/appcast.xml", self.text)

    def test_no_advisory_gate_competes_with_the_release_for_hosted_macos(self) -> None:
        """The release path must not run an advisory universal/auval gate.

        `universal-arch-gate` pinned itself to GitHub-hosted `macos-15` and took
        ~2 hours — the same scarce pool the release's REQUIRED `darwin-x64` legs
        need. At ~14 tags/day it queued ~28 macOS-hours/day of hosted work AHEAD of
        the leg that actually gates publication, while the self-hosted Studios sat
        idle. And it was redundant: nightly-intel.yml's `universal-crosscheck` is
        the same check, and intel-portability.yml covers Intel at PR time.

        Two failure modes here, and both cost releases: an advisory job left in
        `needs` still BLOCKS (continue-on-error makes the RESULT advisory, not the
        dependency), and even out of `needs` it still STARVES.
        """
        self.assertNotIn(
            "universal-arch-gate",
            self.workflow["jobs"],
            "The universal/auval gate is back on the release path. It is redundant "
            "with nightly-intel.yml, and it competes with the release's own "
            "required darwin-x64 legs for the hosted macOS pool.",
        )
        needs = self.workflow["jobs"]["release"]["needs"]
        self.assertEqual(sorted(needs), ["build-cli", "ios-compile-gate", "smoke-cli"])

    def test_no_tag_publishes_without_a_green_ios_compile_gate(self) -> None:
        """Per-PR gates run the iOS compile gate only for iOS-only surfaces, so
        the tag itself must compile for iOS before it publishes.

        Required, not advisory: it is in `needs` AND the publish `if` demands
        its success (`always()` alone would let a failed dependency through).
        It rides the darwin-arm64 leg's resolved runner, never a hosted pool the
        release's own legs wait on, and a 77 skip (SDKs absent) fails it.
        """
        job = self.workflow["jobs"]["ios-compile-gate"]
        self.assertEqual(job["needs"], "resolve-macos-runner")
        self.assertEqual(
            job["runs-on"],
            "${{ fromJSON(needs.resolve-macos-runner.outputs.map)['darwin-arm64'] }}",
        )
        self.assertNotIn("continue-on-error", job)
        run = "\n".join(step.get("run", "") for step in job["steps"])
        self.assertIn('bash test/cmake/test_ios_compile_gate.sh "$GITHUB_WORKSPACE"', run)
        self.assertIn('if [ "$rc" = 77 ]; then', run)
        self.assertIn("exit 1", run)
        checkout = job["steps"][0]
        self.assertEqual(
            checkout["with"]["ref"],
            self.workflow["jobs"]["build-cli"]["steps"][
                next(i for i, st in enumerate(self.workflow["jobs"]["build-cli"]["steps"])
                     if str(st.get("uses", "")).startswith("actions/checkout"))
            ]["with"]["ref"],
            "the gate must compile the same ref the CLI legs build",
        )
        self.assertIn("ios-compile-gate", self.workflow["jobs"]["release"]["needs"])
        self.assertIn("needs.ios-compile-gate.result == 'success'",
                      self.workflow["jobs"]["release"]["if"])

    def test_release_job_checksums_and_publishes_in_one_job(self) -> None:
        generate = "release_checksum_manifest.py generate"
        verify = "release_checksum_manifest.py verify"
        upload = 'gh release upload "${TAG}" release-assets/SHA256SUMS'
        publish = 'gh release edit "${TAG}"'
        for needle in (generate, verify, upload, publish, "--exact-required"):
            self.assertIn(needle, self.text)
        self.assertLess(self.text.index(generate), self.text.index(publish))
        self.assertLess(self.text.index(verify), self.text.index(publish))
        self.assertLess(self.text.index(upload), self.text.index(publish))

    def test_checksum_manifest_covers_every_product_matrix_asset(self) -> None:
        """SHA256SUMS is generated with --exact-required over the asset list
        derived from the product matrix, so every archive a consumer can
        download is covered and a missing or extra one aborts the publish."""
        finalizer = next(
            step
            for step in self.workflow["jobs"]["release"]["steps"]
            if step.get("name") == "Verify assets, generate SHA256SUMS, publish"
        )
        run_block = finalizer["run"]
        self.assertIn("required_assets=(appcast.xml)", run_block)
        self.assertIn("release_asset_names(ProductMatrix.load(", run_block)
        self.assertIn('--required-name "${asset}"', run_block)
        generate = run_block.index("release_checksum_manifest.py generate")
        self.assertIn("--exact-required", run_block[generate:])

        sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
        from release_artifact_contents import ProductMatrix, release_asset_names

        matrix = ProductMatrix.load(REPO_ROOT / "tools/scripts/release_product_matrix.json")
        names = release_asset_names(matrix)
        self.assertEqual(len(names), 2 * len(matrix.active_platforms))
        self.assertEqual(len(set(names)), len(names))
        for platform in matrix.active_platforms:
            self.assertTrue(any(name.startswith(f"pulp-{platform}.") for name in names), platform)
            self.assertIn(f"pulp-sdk-{platform}.tar.gz", names)

    def test_checksum_manifest_floor_is_written_once_in_the_product_matrix(self) -> None:
        """The CLI download paths refuse a release at or above this floor
        when it carries no SHA256SUMS. Both CLIs read it from the matrix, so
        no source file may carry its own copy of the number."""
        matrix = json.loads(
            (REPO_ROOT / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8")
        )
        floor = matrix["checksum_manifest_floor"]
        self.assertRegex(floor, r"^\d+\.\d+\.\d+$")

        cli_cmake = (REPO_ROOT / "tools/cli/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn(
            "pulp_release_matrix_floor(PULP_RELEASE_CHECKSUM_MANIFEST_FLOOR checksum_manifest_floor)",
            cli_cmake,
        )
        rust = (REPO_ROOT / "experimental/pulp-rs/src/install.rs").read_text(encoding="utf-8")
        self.assertIn('include_str!("../../../tools/scripts/release_product_matrix.json")', rust)
        self.assertIn('"checksum_manifest_floor"', rust)

        consumers = [
            REPO_ROOT / "experimental/pulp-rs/src/install.rs",
            *sorted((REPO_ROOT / "tools/cli").glob("*.cpp")),
            *sorted((REPO_ROOT / "tools/cli").glob("*.hpp")),
        ]
        for path in consumers:
            self.assertNotIn(
                f'"{floor}"',
                path.read_text(encoding="utf-8"),
                f"{path.relative_to(REPO_ROOT)} carries its own copy of the floor",
            )

    def test_release_finalizer_uses_authoritative_provenance_floors(self) -> None:
        steps = self.workflow["jobs"]["release"]["steps"]
        finalizer = next(
            step
            for step in steps
            if step.get("name") == "Verify assets, generate SHA256SUMS, publish"
        )
        self.assertEqual(
            finalizer["env"]["DEFAULT_BRANCH"],
            "${{ github.event.repository.default_branch }}",
        )
        run_block = finalizer["run"]
        self.assertIn(
            "authoritative-release-product-matrix.json",
            run_block,
        )
        self.assertIn(
            'selected["sdk_provenance_floor"] = '
            'authoritative["sdk_provenance_floor"]',
            run_block,
        )
        self.assertIn(
            'selected["inspector_sdk_floor"] = '
            'authoritative["inspector_sdk_floor"]',
            run_block,
        )
        self.assertIn(
            'selected["capability_handoff_floor"] = authoritative[',
            run_block,
        )
        self.assertIn(
            'selected["control_broker_floor"] = '
            'authoritative["control_broker_floor"]',
            run_block,
        )
        self.assertIn(
            'selected["control_standalone_host_floor"] = authoritative[',
            run_block,
        )
        self.assertIn(
            'for key, value in authoritative["platform_library_stems"].items()',
            run_block,
        )
        self.assertIn('if key in selected_platforms', run_block)
        self.assertIn(
            'selected["platform_library_stems"].setdefault(key, value)',
            run_block,
        )
        self.assertNotIn("selected = authoritative", run_block)
        self.assertIn(
            '"${matrix_ref}:inspect/include/pulp/inspect/control_registry_digest.inc"',
            run_block,
        )
        self.assertIn('--control-registry-digest "$control_registry_digest"', run_block)
        self.assertIn('--matrix "$publication_matrix"', run_block)
        self.assertNotIn('--matrix "$matrix"', run_block)

    def test_every_user_facing_asset_is_required_before_publish(self) -> None:
        """The exact-required list is DERIVED, and the derivation is complete.

        The finalizer no longer hardcodes per-platform asset names — it derives
        them from the publication matrix's active_platforms via
        release_asset_names(), the same field that selected the build legs. So
        the assertion moves one level up: the workflow must invoke that
        derivation, and the derivation itself (over the FULL inventory) must
        yield every user-facing asset the old hardcoded list demanded.
        """
        self.assertIn("required_assets=(appcast.xml)", self.text)
        self.assertIn("release_asset_names(ProductMatrix.load", self.text)

        sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
        try:
            import release_artifact_contents as rac
        finally:
            sys.path.pop(0)
        full = dataclasses.replace(
            rac.DEFAULT_MATRIX,
            active_platforms=rac.DEFAULT_MATRIX.platforms,
        )
        derived = {"appcast.xml", *rac.release_asset_names(full)}
        self.assertEqual(derived, set(self.REQUIRED_RELEASE_ASSETS))

    def test_republishing_an_already_published_tag_is_a_no_op(self) -> None:
        """Re-dispatch must be idempotent — release-reconcile.yml depends on it.

        A published GitHub release is IMMUTABLE: uploading an asset onto one fails
        hard. The reconciler re-dispatches this workflow to repair stuck releases,
        and the tag may well have been published in between (a slow first run
        finishing, or a human backfilling). So both the create step and the
        finalizer must be skipped when the tag is already published — otherwise
        recovery blows up on exactly the tags that turned out fine.
        """
        steps = self.workflow["jobs"]["release"]["steps"]
        by_name = {s.get("name"): s for s in steps}

        guard = by_name.get("Is this tag already published?")
        self.assertIsNotNone(
            guard, "release job must check for an existing published release."
        )
        self.assertEqual(guard["id"], "existing")

        for step_name in ("Create release", "Verify assets, generate SHA256SUMS, publish"):
            with self.subTest(step=step_name):
                self.assertEqual(
                    by_name[step_name].get("if"),
                    "steps.existing.outputs.published != 'true'",
                    f"`{step_name}` must be skipped when the tag is already "
                    "published, or a re-dispatch will try to write to an "
                    "immutable release.",
                )

    def test_dispatch_version_is_validated_before_shell_output(self) -> None:
        steps = self.workflow["jobs"]["release"]["steps"]
        step = next(step for step in steps if step.get("name") == "Determine version")
        run = step["run"]
        self.assertEqual(step["env"]["DISPATCH_VERSION"], "${{ github.event.inputs.version }}")
        self.assertEqual(step["env"]["REF_NAME"], "${{ github.ref_name }}")
        self.assertIn("^v[0-9]+\\.[0-9]+\\.[0-9]+$", run)
        self.assertIn('TAG="$DISPATCH_VERSION"', run)
        self.assertIn('printf \'tag=%s\\n\' "$TAG"', run)
        self.assertNotIn("github.event.inputs.version", run)

    def test_release_lookup_fails_closed_for_unknown_api_errors(self) -> None:
        steps = self.workflow["jobs"]["release"]["steps"]
        step = next(step for step in steps if step.get("name") == "Is this tag already published?")
        run = step["run"]
        self.assertIn("gh api --include", run)
        self.assertIn("HTTP/[0-9.]+[[:space:]]404", run)
        self.assertIn('exit "$gh_status"', run)
        self.assertNotIn("|| echo \"missing\"", run)

    def test_finalizer_rejects_public_release_created_by_this_job(self) -> None:
        """A create step that leaves a public release must fail closed.

        The create action is third-party and can publish despite its draft input.
        A public release created by this job must therefore go through the same
        asset and checksum verification as a draft, rather than becoming a
        successful no-op.
        """
        steps = self.workflow["jobs"]["release"]["steps"]
        by_name = {step.get("name"): step for step in steps}
        marker = by_name.get("Record release creation")
        self.assertIsNotNone(marker)
        self.assertEqual(marker["id"], "create_release_marker")
        self.assertIn('echo "ran=true" >> "$GITHUB_OUTPUT"', marker["run"])

        finalizer = by_name["Verify assets, generate SHA256SUMS, publish"]
        self.assertEqual(
            finalizer["env"]["CREATE_RAN"],
            "${{ steps.create_release_marker.outputs.ran || 'false' }}",
        )
        run_block = finalizer["run"]
        public_branch = run_block[run_block.index('if [ "${state}" = "false" ]'):]
        self.assertIn('[ "${CREATE_RAN}" = "true" ]', public_branch)
        self.assertIn("refusing to skip verification", public_branch)
        self.assertIn("exit 1", public_branch)

    def test_render_toolchain_skill_describes_text_level_finalizer_check(self) -> None:
        """Keep the skill's release-test claim aligned with its implementation."""
        skill = RENDER_TOOLCHAIN_SKILL.read_text(encoding="utf-8")
        self.assertIn(
            "checks the finalizer's workflow text",
            skill,
        )
        self.assertNotIn(
            "executes the finalizer against a fake `gh`",
            skill,
        )

    def test_runs_are_serialized_on_the_TAG_not_the_dispatch_ref(self) -> None:
        """Same-tag runs must share one concurrency group.

        `github.ref` for a workflow_dispatch is the ref it was dispatched FROM
        (`refs/heads/main`), so keying on it put a repair dispatch for v0.655.0 in
        a DIFFERENT group from v0.655.0's own tag-push run — letting both finalize
        the same release concurrently. softprops/action-gh-release replaces
        same-named assets, so one run could delete an asset out from under the
        other's just-verified exact-asset set and publish an incomplete release.
        """
        group = self.workflow["concurrency"]["group"]
        self.assertIn("inputs.version", group)
        self.assertIn("github.ref_name", group)
        self.assertNotIn(
            "github.ref }}",
            group,
            "release-cli concurrency is keyed on github.ref again — for a "
            "workflow_dispatch that is the dispatch ref (main), not the tag being "
            "built, so a repair run can race the tag's own run.",
        )
        self.assertIs(self.workflow["concurrency"]["cancel-in-progress"], False)

    def test_release_cli_must_never_set_a_run_name(self) -> None:
        """A `run-name` on this workflow stops every release from getting a runner.

        GitHub returns `run-name` as `workflow_run.name` in the REST API — it
        REPLACES the workflow name rather than sitting alongside it. The self-hosted
        tartci supervisor that provisions this workflow's macOS VMs selects its work
        with `select(.name == "Release CLI")`. So the moment a run-name is set, every
        release run is invisible to it: it reports `queued=0`, never boots a VM, and
        the required `darwin-arm64` leg queues forever. No macOS runner, no release.

        This shipped once, to let release-reconcile.yml attribute repair runs, and it
        silently broke the release lane. The tag belongs in a JOB name instead.
        """
        self.assertNotIn(
            "run-name",
            self.workflow,
            "release-cli.yml set a `run-name`. That hides every release run from the "
            "tartci supervisor (which matches `.name == \"Release CLI\"`), so no "
            "macOS VM is ever provisioned and NO RELEASE CAN BUILD. Put the tag in a "
            "job name instead.",
        )

    def test_the_tag_is_carried_in_a_job_name_for_repair_attribution(self) -> None:
        """release-reconcile.py resolves a dispatch run's tag from its job names."""
        name = self.workflow["jobs"]["resolve-macos-runner"]["name"]
        self.assertIn("inputs.version", name)
        self.assertIn("github.ref_name", name)

    def test_publish_transaction_is_globally_serialized(self) -> None:
        """The latest-pointer decision is a read-then-write; serialize it.

        Releases now finish OUT OF ORDER, so two tags could otherwise both read
        while an older tag was latest, both conclude they are greatest, and the
        later write would move /releases/latest BACKWARD.
        """
        job = self.workflow["jobs"]["release"]
        self.assertEqual(job["concurrency"]["group"], "release-publish")
        self.assertIs(job["concurrency"]["cancel-in-progress"], False)

    def test_latest_pointer_cannot_move_backward(self) -> None:
        """Releases now complete OUT OF ORDER, so `--latest` must be conditional.

        A slow v0.645 can finish after a fast v0.646. Unconditionally claiming the
        latest-release pointer (what the old coordinator did) would regress
        /releases/latest to the older tag.
        """
        self.assertIn("latest_flag=\"--latest=false\"", self.text)
        self.assertIn("greatest published SemVer", self.text)


class NightlyIsTheRealIntelGate(unittest.TestCase):
    """Removing the release gate is only safe if the nightly one actually asserts.

    The release path used to carry a BLOCKING dual-arch auval gate. It is gone — a
    redundant canary for a universal build we do not ship (the release ships thin
    per-arch binaries), sitting on the same starved hosted macOS pool the release
    itself needs.

    "Redundant" was only half true when that argument was made. nightly-intel's
    universal-crosscheck did assert the universal build and the lipo/codesign
    checks, but its auval step ran `auval ... | tail -5 || true` and `Compute
    result` never even read the outcome — so auval was, in practice, asserted
    NOWHERE but the release gate. These tests make the redundancy real.
    """

    @classmethod
    def setUpClass(cls) -> None:
        path = REPO_ROOT / ".github" / "workflows" / "nightly-intel.yml"
        cls.text = path.read_text(encoding="utf-8")

    def test_nightly_auval_asserts_the_terminal_success_marker(self) -> None:
        self.assertIn("grep -q 'AU VALIDATION SUCCEEDED'", self.text)

    def test_nightly_auval_does_not_throw_its_result_away(self) -> None:
        self.assertNotIn(
            "auval -v aufx PGan Pulp 2>&1 | tail -5 || true",
            self.text,
            "nightly-intel's auval is print-only again. It is the ONLY place "
            "dual-arch auval is asserted now that the release gate is removed.",
        )

    def test_nightly_auval_never_uses_the_sigpipe_prone_pipeline(self) -> None:
        """`auval | tee | grep -q PASS` under pipefail is a false-failure machine.

        `grep -q` exits on its first match and SIGPIPEs `tee`, failing the step even
        though auval printed "AU VALIDATION SUCCEEDED" — and bare `PASS` matches a
        per-subtest line that prints even on an overall failure. This bug is what
        got auval misdiagnosed as flaky, and it wedged the release pipeline.
        """
        self.assertNotIn("tee /dev/stderr | grep -q", self.text)
        self.assertNotIn("grep -q 'PASS'", self.text)

    def test_nightly_result_counts_auval(self) -> None:
        self.assertIn("steps.auval.outputs.status", self.text)
        self.assertIn('[ "$auval" = "pass" ]', self.text)

    def test_universal_capability_proof_precedes_build(self) -> None:
        proof = self.text.index("Verify both universal Skia capability slices")
        configure = self.text.index("Configure (universal arm64;x86_64)")
        self.assertLess(proof, configure)
        self.assertIn("--platform darwin-universal", self.text[proof:configure])
        self.assertIn("--result skia-universal-capabilities.json", self.text[proof:configure])

    def test_nightly_result_counts_universal_capabilities(self) -> None:
        self.assertIn("steps.capabilities.outputs.status", self.text)
        self.assertIn('[ "$capabilities" = "pass" ]', self.text)
        self.assertIn("skia-universal-capabilities.json", self.text)

    def test_nightly_watchdog_reports_capability_failure_surface(self) -> None:
        self.assertIn(
            "capabilities: ${{ steps.capabilities.outputs.status }}", self.text
        )
        self.assertIn(
            "B_CAPABILITIES: ${{ needs.universal-crosscheck.outputs.capabilities }}",
            self.text,
        )
        self.assertIn("Skia universal capabilities", self.text)
        self.assertIn("capability-step log first", self.text)
        self.assertIn("skia-universal-capabilities.json", self.text)


class EveryLegIsIndividuallyRoutable(unittest.TestCase):
    """Each release leg must pick its runner from the resolver map.

    Before this, only the macOS legs were variable-driven; every other leg fell
    through to `|| matrix.os` — a literal GitHub-hosted label. That single
    fallthrough is the entire reason Linux and Windows releases could not use the
    self-hosted VMs that were already booted and idle on the local pool. The VMs
    were there; the wiring was not.

    Routing is now DATA (a platform -> runs-on map), so moving a leg between
    GitHub, the local pool, or ONE specific machine is a repo variable — never a
    code change. That matters because a slow SDK build hogging a box you need for
    something else has to be movable in one command.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.workflow = yaml.safe_load(RELEASE_CLI.read_text(encoding="utf-8"))

    def test_build_and_smoke_legs_index_the_resolver_map(self) -> None:
        for job, output in (("build-cli", "map"), ("smoke-cli", "smoke_map")):
            with self.subTest(job=job):
                runs_on = self.workflow["jobs"][job]["runs-on"]
                self.assertIn(f"resolve-macos-runner.outputs.{output})", runs_on)
                self.assertIn("matrix.platform", runs_on)

    def test_no_leg_falls_through_to_a_hardcoded_hosted_label(self) -> None:
        """`|| matrix.os` is the bug: it pins a leg to GitHub with no way out."""
        for job in ("build-cli", "smoke-cli"):
            with self.subTest(job=job):
                self.assertNotIn(
                    "|| matrix.os",
                    self.workflow["jobs"][job]["runs-on"],
                    "A release leg falls through to its literal GitHub-hosted label "
                    "again, so it cannot be routed to the local pool without editing "
                    "the workflow.",
                )

    def test_the_resolver_checks_out_the_repo_before_running_its_script(self) -> None:
        """The resolver is a repo script; without a checkout the job dies at once."""
        steps = self.workflow["jobs"]["resolve-macos-runner"]["steps"]
        self.assertTrue(str(steps[0].get("uses", "")).startswith("actions/checkout"))

    def test_darwin_x64_prefers_the_dedicated_release_tart_pool(self) -> None:
        steps = self.workflow["jobs"]["resolve-macos-runner"]["steps"]
        resolver = next(step for step in steps if step.get("id") == "resolve")
        selector = resolver["env"]["DARWIN_X64"]
        per_leg = selector.index("PULP_RELEASE_DARWIN_X64_RUNS_ON_JSON")
        release_pool = selector.index("PULP_RELEASE_MACOS_RUNS_ON_JSON")
        legacy_intel = selector.index("PULP_INTEL_RELEASE_MACOS_RUNS_ON_JSON")
        self.assertLess(per_leg, release_pool)
        self.assertLess(release_pool, legacy_intel)

    def test_darwin_x64_remains_an_arm_cross_compile_not_native_intel(self) -> None:
        # The include lists are derived (release_build_matrix.py, filtered by
        # active_platforms), so the invariant lives in the leg map: whenever
        # darwin-x64 is active it must build on the macos-15-xcompile
        # sentinel, never the flaky native macos-15-intel image.
        sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
        try:
            import release_build_matrix
        finally:
            sys.path.pop(0)
        darwin_x64 = release_build_matrix.BUILD_LEGS["darwin-x64"]
        self.assertEqual(darwin_x64["os"], "macos-15-xcompile")
        self.assertNotEqual(darwin_x64["os"], "macos-15-intel")
        for job in ("build-cli", "smoke-cli"):
            include = self.workflow["jobs"][job]["strategy"]["matrix"]["include"]
            self.assertIsInstance(include, str)
            self.assertIn("fromJSON", include)


class TrustedReleaseControlPlaneRouting(unittest.TestCase):
    """Only trusted release resolver jobs may reuse persistent Linux capacity."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.release_text = RELEASE_CLI.read_text(encoding="utf-8")
        cls.sign_text = SIGN_AND_RELEASE.read_text(encoding="utf-8")
        cls.release = yaml.safe_load(cls.release_text)
        cls.sign = yaml.safe_load(cls.sign_text)

    def test_resolvers_prefer_dedicated_then_existing_linux_selector(self) -> None:
        for workflow in (self.release, self.sign):
            with self.subTest(workflow=workflow["name"]):
                runs_on = workflow["jobs"]["resolve-macos-runner"]["runs-on"]
                dedicated = runs_on.index("PULP_RELEASE_CONTROL_LINUX_RUNS_ON_JSON")
                existing = runs_on.index("PULP_LOCAL_LINUX_RUNS_ON_JSON")
                fallback = runs_on.index('"ubuntu-latest"')
                self.assertLess(dedicated, existing)
                self.assertLess(existing, fallback)

    def test_release_control_workflows_never_accept_untrusted_pr_events(self) -> None:
        for text in (self.release_text, self.sign_text):
            with self.subTest(workflow=text.splitlines()[0]):
                trigger_block = text.split("\n# Never cancel", 1)[0]
                self.assertNotIn("pull_request:", trigger_block)
                self.assertNotIn("merge_group:", trigger_block)

    def test_release_resolver_checks_out_trusted_main_control_code(self) -> None:
        steps = self.release["jobs"]["resolve-macos-runner"]["steps"]
        checkouts = [step for step in steps if "uses" in step]
        self.assertGreaterEqual(len(checkouts), 1)
        for checkout in checkouts:
            self.assertEqual(
                checkout["with"]["ref"],
                "${{ github.event.repository.default_branch }}",
            )


class SignAndReleaseCannotTouchTheRelease(unittest.TestCase):
    """sign-and-release.yml must be structurally incapable of gating a release.

    It formerly polled `gh release view` 150 times at 20s (50 minutes) for a draft
    that release-cli does not create until its full build matrix finishes — which
    really takes 70-165+ minutes. So on every slow release, this workflow failed by
    timeout, and the coordinator then withheld an otherwise-complete release.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = SIGN_AND_RELEASE.read_text(encoding="utf-8")
        cls.workflow = yaml.safe_load(cls.text)

    def test_no_polling_for_the_release(self) -> None:
        for needle in ("gh release view", "gh release upload", "gh release edit"):
            self.assertNotIn(
                needle,
                self.text,
                f"sign-and-release.yml must not run `{needle}`. release-cli.yml's "
                "`release` job is the sole writer of the GitHub Release; a second "
                "writer here can only ever delay or clobber it.",
            )

    def test_contents_scope_is_read_only(self) -> None:
        """Withholding the write scope is what makes single-ownership structural."""
        perms = self.workflow["jobs"]["build-and-sign-macos"]["permissions"]
        self.assertEqual(
            perms.get("contents"),
            "read",
            "sign-and-release.yml regained `contents: write`. It has no business "
            "writing to a release — release-cli.yml owns publication.",
        )


class NoSupersedeReaper(unittest.TestCase):
    """auto-release.yml must never cancel a release run or delete a release.

    The "supersede reaper" cancelled any in-flight release-cli / sign-and-release
    run, and DELETED any draft release, whose tag was older than the latest
    published release. Because the pipeline (70-165+ min) outlasts the gap between
    tags (~100 min), releases routinely complete out of order — so "older SemVer"
    did not mean "obsolete", and the reaper destroyed healthy, in-flight releases.
    """

    @classmethod
    def setUpClass(cls) -> None:
        path = REPO_ROOT / ".github" / "workflows" / "auto-release.yml"
        cls.text = path.read_text(encoding="utf-8")
        cls.workflow = yaml.safe_load(cls.text)

    def test_no_actions_write_scope(self) -> None:
        self.assertNotIn(
            "actions",
            self.workflow.get("permissions", {}),
            "auto-release.yml regained an `actions` scope. Without it the workflow "
            "CANNOT cancel a release run, which is the point: the reaper is not "
            "meant to be re-addable by accident.",
        )

    def test_does_not_cancel_runs_or_delete_releases(self) -> None:
        # Match the destructive CALLS, not any string containing a run URL — the
        # stranded-fix/feat tracker legitimately embeds an .../actions/runs/<id>
        # link in an issue body.
        for forbidden in (
            "/cancel",          # POST /repos/…/actions/runs/{id}/cancel
            '"DELETE"',         # DELETE /repos/…/releases/{id}
            "-X DELETE",
            "gh run cancel",
            "gh release delete",
        ):
            self.assertNotIn(
                forbidden,
                self.text,
                f"auto-release.yml contains {forbidden!r} — it is cancelling runs "
                "or deleting releases again. Nothing in the release path may "
                "destroy work that is still in flight.",
            )


class ReleaseReconcilerIsTheSingleWatchdog(unittest.TestCase):
    """One reconciler that FIXES, not four watchdogs that only report.

    release-guard, release-health, release-cli-watchdog and release-draft-stuck-check
    filed 413 issues in two weeks and fixed nothing; recovery was always a human
    running `gh workflow run` by hand. Their grace windows (15/30/45/60 min) were
    all below the real pipeline duration, so they also alarmed on healthy releases.
    """

    RETIRED = [
        "release-guard.yml",
        "release-health.yml",
        "release-cli-watchdog.yml",
        "release-draft-stuck-check.yml",
    ]

    def test_retired_watchdogs_stay_retired(self) -> None:
        for name in self.RETIRED:
            self.assertFalse(
                (REPO_ROOT / ".github" / "workflows" / name).exists(),
                f"{name} is back. Release health belongs to release-reconcile.yml, "
                "which re-dispatches stuck releases and keeps ONE incident issue. "
                "Adding another reporter re-creates the issue firehose.",
            )

    def test_reconciler_exists_and_can_dispatch_but_not_cancel(self) -> None:
        path = REPO_ROOT / ".github" / "workflows" / "release-reconcile.yml"
        self.assertTrue(path.exists(), "release-reconcile.yml is missing.")
        workflow = yaml.safe_load(path.read_text(encoding="utf-8"))
        perms = workflow["permissions"]
        self.assertEqual(perms["actions"], "write")   # to re-dispatch release-cli
        self.assertEqual(perms["contents"], "read")   # never writes release state


class ReleaseArtifactAttestations(unittest.TestCase):
    """Release workflows should emit build provenance attestations."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.release_cli = RELEASE_CLI.read_text(encoding="utf-8")
        cls.sign_and_release = SIGN_AND_RELEASE.read_text(encoding="utf-8")

    def test_release_cli_attests_cli_and_sdk_archives(self) -> None:
        self.assertIn("id-token: write", self.release_cli)
        self.assertIn("attestations: write", self.release_cli)
        self.assertIn("name: Attest CLI and SDK artifacts", self.release_cli)
        self.assertIn("uses: actions/attest@v4", self.release_cli)
        self.assertIn("pulp-${{ matrix.platform }}.*", self.release_cli)
        self.assertIn("pulp-sdk-${{ matrix.platform }}.*", self.release_cli)

    def test_release_cli_attests_the_appcast_it_now_generates(self) -> None:
        """The appcast attestation follows the appcast into release-cli.

        It used to live in sign-and-release, which no longer produces the feed and
        no longer holds the write scopes to attest anything onto a release.
        """
        self.assertIn("name: Attest appcast", self.release_cli)
        self.assertIn("subject-path: artifacts/appcast.xml", self.release_cli)
        self.assertNotIn("name: Attest appcast", self.sign_and_release)


class ReleaseBotSshSigning(unittest.TestCase):
    """Automation-created release refs must be signed by the release bot."""

    BOT_EMAIL = "25807+danielraffel@users.noreply.github.com"

    @classmethod
    def setUpClass(cls) -> None:
        cls.auto_release = AUTO_RELEASE.read_text(encoding="utf-8")
        cls.version_at_land = VERSION_AT_LAND.read_text(encoding="utf-8")
        cls.helper = RELEASE_SIGNING_HELPER.read_text(encoding="utf-8")
        cls.shipyard_config = SHIPYARD_CONFIG.read_text(encoding="utf-8")

    def test_signing_helper_requires_release_bot_private_key_secret(self) -> None:
        self.assertIn("RELEASE_BOT_SSH_SIGNING_KEY:?RELEASE_BOT_SSH_SIGNING_KEY", self.helper)
        self.assertIn("git config --local gpg.format ssh", self.helper)
        self.assertIn('git config --local gpg.ssh.program "${ssh_program}"', self.helper)
        self.assertIn("git config --local user.signingkey", self.helper)
        self.assertIn("git config --local commit.gpgsign true", self.helper)
        self.assertIn("git config --local tag.gpgSign true", self.helper)
        self.assertNotIn("git config --global", self.helper)
        self.assertIn(self.BOT_EMAIL, self.helper)

    def test_signing_helper_overrides_inherited_program_without_global_writes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = root / "repo"
            repo.mkdir()
            subprocess.run(["git", "init", "--quiet"], cwd=repo, check=True)
            key = root / "source-key"
            subprocess.run(
                ["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(key)],
                check=True,
            )
            global_config = root / "global.gitconfig"
            subprocess.run(
                ["git", "config", "--file", str(global_config), "gpg.ssh.program", "/bin/false"],
                check=True,
            )
            env = os.environ.copy()
            env.update(
                {
                    "GIT_CONFIG_GLOBAL": str(global_config),
                    "RELEASE_BOT_SSH_SIGNING_KEY": key.read_text(encoding="utf-8"),
                    "RUNNER_TEMP": str(root / "runner-temp"),
                }
            )

            subprocess.run(["bash", str(RELEASE_SIGNING_HELPER)], cwd=repo, env=env, check=True)

            effective = subprocess.run(
                ["git", "config", "--get", "gpg.ssh.program"],
                cwd=repo,
                env=env,
                check=True,
                capture_output=True,
                text=True,
            ).stdout.strip()
            self.assertEqual(effective, subprocess.run(
                ["sh", "-c", "command -v ssh-keygen"],
                check=True,
                capture_output=True,
                text=True,
            ).stdout.strip())
            self.assertEqual(
                subprocess.run(
                    ["git", "config", "--file", str(global_config), "gpg.ssh.program"],
                    check=True,
                    capture_output=True,
                    text=True,
                ).stdout.strip(),
                "/bin/false",
            )

    def test_auto_release_signs_version_tags(self) -> None:
        self.assertIn("name: Configure release bot SSH signing", self.auto_release)
        self.assertIn("RELEASE_BOT_SSH_SIGNING_KEY: ${{ secrets.RELEASE_BOT_SSH_SIGNING_KEY }}", self.auto_release)
        self.assertIn("bash tools/scripts/configure_release_bot_ssh_signing.sh", self.auto_release)
        self.assertIn(f'git config user.email "{self.BOT_EMAIL}"', self.auto_release)
        self.assertIn('git tag -s "$tag"', self.auto_release)
        self.assertNotIn('git tag -a "$tag"', self.auto_release)
        self.assertLess(
            self.auto_release.index("name: Configure release bot SSH signing"),
            self.auto_release.index("name: Create tags for moved surfaces"),
        )

    def test_version_bump_commits_use_signed_bot_identity(self) -> None:
        self.assertIn("name: Configure release bot SSH signing", self.version_at_land)
        self.assertIn(
            "RELEASE_BOT_SSH_SIGNING_KEY: ${{ secrets.RELEASE_BOT_SSH_SIGNING_KEY }}",
            self.version_at_land,
        )
        self.assertIn("bash tools/scripts/configure_release_bot_ssh_signing.sh", self.version_at_land)

    def test_version_bump_can_render_the_changelog(self) -> None:
        # The bump commit carries CHANGELOG.md, rendered by Shipyard; the
        # binary has to be on PATH before the step that writes the bump.
        install = self.version_at_land.index("./tools/install-shipyard.sh")
        assign = self.version_at_land.index("name: Assign versions (single-writer push)")
        self.assertLess(install, assign)
        self.assertIn('echo "$HOME/.local/bin" >> "$GITHUB_PATH"', self.version_at_land)


class StrandedReleaseTrackerWorkflow(unittest.TestCase):
    """The stranded-release detector must produce actionable trackers.

    SHA-keyed trackers have no semantic version in their title, so the daily
    version reaper must skip them without aborting its entire sweep.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.auto_release = AUTO_RELEASE.read_text(encoding="utf-8")
        cls.watchdog_reaper = WATCHDOG_REAPER.read_text(encoding="utf-8")
        cls.version_skill_check = VERSION_SKILL_CHECK.read_text(encoding="utf-8")

    def test_version_gate_reruns_when_pr_title_is_edited(self) -> None:
        self.assertRegex(
            self.version_skill_check,
            r"(?m)^\s{4}types:\s*\[opened, synchronize, reopened, edited\]\s*$",
        )

    def test_version_gate_reports_expected_tags_to_pr_queue(self) -> None:
        self.assertIn("name: Report expected release tags", self.version_skill_check)
        self.assertIn(
            "python3 tools/scripts/pr_release_tag_report.py",
            self.version_skill_check,
        )
        self.assertIn("github.event_name == 'pull_request'", self.version_skill_check)
        self.assertIn("github.base_ref == 'main'", self.version_skill_check)
        self.assertIn('--pr-title "$GITHUB_PR_TITLE"', self.version_skill_check)
        self.assertIn('tee -a "$GITHUB_STEP_SUMMARY"', self.version_skill_check)

    def test_catch_up_command_analyzes_the_stranded_merge(self) -> None:
        self.assertIn(
            "--base %s --head %s",
            self.auto_release,
        )
        self.assertIn('"$range_base" "$HEAD_SHA"', self.auto_release)
        self.assertIn("--apply-version-base HEAD", self.auto_release)
        self.assertIn("--recover-stranded-release", self.auto_release)
        self.assertIn("--recover-surfaces %s", self.auto_release)
        self.assertIn("--recover-levels %s", self.auto_release)
        self.assertIn("git fetch origin main", self.auto_release)
        self.assertIn("origin/main", self.auto_release)
        self.assertIn('--require-bump-for-fix-feat --pr-title ""', self.auto_release)
        self.assertNotIn(
            'echo "   python3 tools/scripts/version_bump_check.py --mode=apply"',
            self.auto_release,
            "A fresh catch-up branch equals origin/main, so the default range "
            "is empty and --mode=apply would edit nothing.",
        )

    def test_detector_provisions_its_release_stuck_label(self) -> None:
        self.assertIn(
            'gh api -X POST "/repos/${GITHUB_REPOSITORY}/labels"',
            self.auto_release,
        )
        self.assertIn('-f name="release-stuck"', self.auto_release)
        self.assertIn('>/dev/null 2>&1 || true', self.auto_release)

    def test_unresolved_revert_of_metadata_fails_closed(self) -> None:
        self.assertIn(
            'git rev-parse --verify --quiet --end-of-options "${revert_sha}^{commit}"',
            self.auto_release,
        )

    def test_squash_guard_reads_embedded_source_skip_trailers(self) -> None:
        """A bypass a merge-queue squash buried mid-body must still count, and
        one that is merely quoted there must not.

        Both calls live in `release_trailer_guard.py`, over the same parse the
        pre-merge gates use; `test_release_trailer_guard.py` exercises that
        behaviour against the step body extracted from this workflow. What is
        asserted here is the routing — that the step has not grown a pattern of
        its own back, which is how it came to honour a quoted example.
        """
        self.assertIn("COMMIT_MESSAGES squash body", self.auto_release)
        self.assertIn(
            "python3 tools/scripts/release_trailer_guard.py", self.auto_release
        )
        self.assertIn("guard release-skip HEAD", self.auto_release)
        self.assertIn("guard version-bump-skip HEAD", self.auto_release)
        self.assertIn("--query release-skip --ref \"$sha\"", self.auto_release)
        self.assertIn(
            "Unresolved Revert-Of trailer; treating this as an ordinary change",
            self.auto_release,
        )

    def test_stranded_detector_classifies_the_whole_push_range(self) -> None:
        self.assertIn("tracker_opt_out=0", self.auto_release)
        self.assertIn("BEFORE_SHA: ${{ github.event.before }}", self.auto_release)
        self.assertIn("FIRST_PUSH_SHA", self.auto_release)
        self.assertIn("git fetch --no-tags origin", self.auto_release)
        self.assertIn("classify-unreleased-range", self.auto_release)
        self.assertIn('sdk_covered="$SDK_SHOULD_TAG"', self.auto_release)
        self.assertIn("sdk_skip_bump=$sdk_skip_bump", self.auto_release)
        self.assertIn("SDK_SKIP_BUMP: ${{ steps.versions.outputs.sdk_skip_bump }}", self.auto_release)
        self.assertIn('"${SDK_SKIP_BUMP:--}" "${PLUGIN_SKIP_BUMP:--}"', self.auto_release)
        self.assertIn("refs/pull/${pr_number}/head:${source_ref}", self.auto_release)
        self.assertIn('"$source_base" "$source_head"', self.auto_release)
        self.assertIn("uncovered_surfaces", self.auto_release)
        self.assertIn("Live release signal", self.auto_release)

    def test_reaper_neutralizes_sha_tracker_version_miss(self) -> None:
        # A SHA-keyed tracker's title carries no semantic version, so the version
        # grep matches nothing and exits 1. Under `set -euo pipefail` that would
        # abort the whole daily sweep before the version trackers are reaped, so
        # the miss must stay neutralized and take its own branch.
        self.assertIn("| head -1 || true)", self.watchdog_reaper)
        self.assertIn('if [ -z "$ver" ]; then', self.watchdog_reaper)
        # That branch no longer just skips: it parses the body for the tip SHA
        # and uncovered surfaces and decides from the tags that contain the
        # commit. Anything it cannot establish leaves the tracker OPEN — closing
        # blind would mark a still-unreleased change as shipped.
        self.assertIn("reap_stranded_tracker.py parse", self.watchdog_reaper)
        self.assertIn("reap_stranded_tracker.py decide", self.watchdog_reaper)
        self.assertIn("leaving open", self.watchdog_reaper)


class ReleaseCliLatestPointer(unittest.TestCase):
    """Manual release-cli backfills must not move GitHub's latest pointer."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = RELEASE_CLI.read_text(encoding="utf-8")

    def _find_release_job_block(self) -> str:
        match = re.search(
            r"^  release:\n(?P<body>.*?)(?=^  [A-Za-z0-9_-]+:|\Z)",
            self.text,
            re.MULTILINE | re.DOTALL,
        )
        self.assertIsNotNone(match, "could not locate release-cli.yml release job")
        return match.group("body")

    def _find_step_block(self, step_name: str) -> str:
        pattern = re.compile(
            rf"-\s*name:\s*{re.escape(step_name)}\s*\n"
            r"(.+?)(?=\n\s*-\s*name:|\Z)",
            re.DOTALL,
        )
        match = pattern.search(self.text)
        self.assertIsNotNone(match, f"could not locate `{step_name}` step")
        return match.group(0)

    def test_manual_dispatch_make_latest_input_defaults_false(self) -> None:
        input_match = re.search(
            r"make_latest:\s*\n(?P<body>(?:\s{8,}[^\n]*\n)+)",
            self.text,
        )
        self.assertIsNotNone(input_match, "release-cli.yml must define a make_latest input")
        input_block = input_match.group("body")
        self.assertIn("type: boolean", input_block)
        self.assertIn("default: false", input_block)

    def test_create_step_defers_the_latest_pointer_to_the_publish_step(self) -> None:
        """The create step must not claim `latest`; the publish step decides.

        `softprops/action-gh-release` can only be told latest-or-not up front,
        which cannot express "only if this is the greatest published SemVer". With
        releases now completing OUT OF ORDER (a slow v0.645 finishing after a fast
        v0.646), that guard is the difference between a correct pointer and
        regressing /releases/latest to an older tag.
        """
        step_block = self._find_step_block("Create release")
        self.assertIn("make_latest: false", step_block)
        self.assertNotIn(
            "make_latest: true",
            step_block,
            "Unconditional make_latest lets an out-of-order or backfilled release "
            "move GitHub's /releases/latest pointer backward.",
        )

    def test_release_job_permissions_cover_body_composition(self) -> None:
        job_block = self._find_release_job_block()
        self.assertIn("contents: write", job_block)
        self.assertIn("issues: read", job_block)


class ActivePlatformsDeriveTheReleaseMatrix(unittest.TestCase):
    """release-cli.yml must derive legs AND asset contract from active_platforms.

    The build/smoke matrices, the publish-time content verification, and the
    exact-required asset list all read release_product_matrix.json's
    active_platforms. A hardcoded platform list in any of those places can
    disagree with the others — and the expensive failure mode is exactly
    that: a 1-2h matrix that publishes nothing because the finalizer demanded
    an asset no leg was asked to build (or vice versa).
    """

    def setUp(self) -> None:
        self.assertTrue(RELEASE_CLI.exists(), f"missing: {RELEASE_CLI}")
        self.text = RELEASE_CLI.read_text()

    def test_matrix_legs_come_from_the_unit_tested_resolver(self) -> None:
        self.assertIn(
            "python3 tools/scripts/release_build_matrix.py --github-output",
            self.text,
        )
        self.assertRegex(
            self.text,
            r"include:\s*\$\{\{\s*fromJSON\(needs\.resolve-macos-runner\.outputs\.build_include\)\s*\}\}",
        )
        self.assertRegex(
            self.text,
            r"include:\s*\$\{\{\s*fromJSON\(needs\.resolve-macos-runner\.outputs\.smoke_include\)\s*\}\}",
        )

    def test_no_hardcoded_platform_include_entries_remain(self) -> None:
        # A stray static include row would run regardless of the knob and
        # desync the matrix from the asset contract.
        self.assertNotRegex(self.text, r"platform:\s*linux-x64")
        self.assertNotRegex(self.text, r"platform:\s*windows-arm64")
        self.assertNotRegex(self.text, r"platform:\s*darwin-arm64")

    def test_publish_imports_active_platforms_from_the_default_branch(
        self,
    ) -> None:
        self.assertIn('selected["active_platforms"]', self.text)
        self.assertIn(
            'authoritative.get(\n              "active_platforms", authoritative["platforms"]\n          )',
            self.text,
        )

    def test_required_assets_derive_from_the_publication_matrix(self) -> None:
        self.assertIn("required_assets=(appcast.xml)", self.text)
        self.assertIn("release_asset_names(ProductMatrix.load", self.text)
        # The old hardcoded contract must be gone: a literal per-platform
        # asset name in the finalizer would resurrect the desync.
        self.assertNotIn("pulp-sdk-windows-x64.tar.gz", self.text)
        self.assertNotIn("pulp-linux-arm64.tar.gz", self.text)

    def test_appcast_floor_comes_from_whichever_darwin_legs_built(self) -> None:
        self.assertIn(
            "FLOOR_FILES=(artifacts/pulp-darwin-*/pulp-darwin-*.min-os)",
            self.text,
        )
        self.assertIn(
            "no darwin min-os floor artifacts found", self.text
        )


class SignAndReleaseMacosRoutingTest(unittest.TestCase):
    """Signing must share release-cli's dedicated macOS runner priority."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = SIGN_AND_RELEASE.read_text(encoding="utf-8")

    def test_dedicated_release_runner_precedes_hosted_fallback(self) -> None:
        release_pos = self.text.index("PULP_RELEASE_MACOS_RUNS_ON_JSON")
        namespace_pos = self.text.index("PULP_NAMESPACE_BUILD_MACOS_RUNS_ON_JSON")
        fallback_pos = self.text.index('selector=\'["macos-15"]\'')
        self.assertNotIn("PULP_LOCAL_MACOS_RUNS_ON_JSON", self.text)
        self.assertLess(release_pos, namespace_pos)
        self.assertLess(namespace_pos, fallback_pos)

    def test_signing_keychain_is_unique_and_always_cleaned_up(self) -> None:
        self.assertIn("pulp-signing-${GITHUB_RUN_ID}-${GITHUB_RUN_ATTEMPT}", self.text)
        self.assertIn("PREVIOUS_DEFAULT_KEYCHAIN", self.text)
        self.assertIn("s/^[[:space:]]*//", self.text)
        self.assertIn("s/[[:space:]]*$//", self.text)
        self.assertIn("name: Clean up signing keychain", self.text)
        self.assertIn("if: always() && env.SIGNING_KEYCHAIN != ''", self.text)
        self.assertIn('security delete-keychain "$SIGNING_KEYCHAIN"', self.text)


class ReleaseClassLabelOptIn(unittest.TestCase):
    """PULP_RELEASE_CLASS_TOKENS gates the release class label on all three
    release workflows. Unset must dispatch exactly today's runs-on; `1`/`true`
    appends the class once (dropping the legacy gate label, as build.yml does);
    any other value is ignored with a `::notice::` naming the fix.

    Each workflow's real resolve step is executed, so the assertion is on the
    `runs_on_json` the job would actually dispatch."""

    GATE = '["self-hosted","macOS","ARM64","pulp-build-vm","pulp-gate-fast"]'
    # Deliberately non-canonical spacing: "unchanged" means byte-identical.
    SPACED = '[ "self-hosted", "macOS", "ARM64", "pulp-build-vm", "pulp-gate-fast" ]'

    CASES = (
        # (workflow, class label, env key holding the selector)
        (SIGN_AND_RELEASE, "pulp-release-tagged", "RELEASE_JSON"),
        (RELEASE_PATH_PR_GATE, "pulp-release-pr-gate", "PR_GATE_JSON"),
        (RELEASE_CLI, "pulp-release-tagged", "DARWIN_ARM64"),
    )

    @staticmethod
    def _step(workflow: Path) -> dict:
        doc = yaml.safe_load(workflow.read_text(encoding="utf-8"))
        steps = doc["jobs"]["resolve-macos-runner"]["steps"]
        return next(step for step in steps if step.get("id") == "resolve")

    def _run(self, workflow: Path, env: dict[str, str]) -> tuple[str, str]:
        step = self._step(workflow)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "out"
            out.write_text("", encoding="utf-8")
            run_env = {
                "PATH": os.environ.get("PATH", ""),
                "GITHUB_OUTPUT": str(out),
                "PYTHONDONTWRITEBYTECODE": "1",
            }
            run_env.update(env)
            proc = subprocess.run(
                ["bash", "-c", step["run"]], cwd=REPO_ROOT, env=run_env,
                capture_output=True, text=True, encoding="utf-8", check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            lines = [
                line for line in out.read_text(encoding="utf-8").splitlines()
                if line.startswith("runs_on_json=")
            ]
        self.assertEqual(len(lines), 1, lines)
        return lines[0].removeprefix("runs_on_json="), proc.stderr

    def test_every_workflow_wires_the_opt_in_variable(self) -> None:
        for workflow, _label, _key in self.CASES:
            with self.subTest(workflow=workflow.name):
                env = self._step(workflow)["env"]
                self.assertEqual(
                    env["PULP_RELEASE_CLASS_TOKENS"],
                    "${{ vars.PULP_RELEASE_CLASS_TOKENS }}",
                )

    def test_unset_dispatches_todays_selector_byte_for_byte(self) -> None:
        for workflow, _label, key in self.CASES:
            for flag in (None, ""):
                with self.subTest(workflow=workflow.name, flag=flag):
                    env = {key: self.SPACED}
                    if flag is not None:
                        env["PULP_RELEASE_CLASS_TOKENS"] = flag
                    got, err = self._run(workflow, env)
                    if workflow is RELEASE_CLI:
                        # release-cli re-serialises through json.dumps today.
                        self.assertEqual(got, json.dumps(json.loads(self.SPACED)))
                    else:
                        self.assertEqual(got, self.SPACED)
                    self.assertNotIn("::notice::", err)

    def test_unset_hosted_fallback_is_unchanged(self) -> None:
        for workflow, _label, _key in self.CASES:
            with self.subTest(workflow=workflow.name):
                got, _err = self._run(workflow, {})
                self.assertEqual(json.loads(got), ["macos-15"])

    def test_opt_in_appends_the_class_once(self) -> None:
        for workflow, label, key in self.CASES:
            for flag in ("1", "true"):
                with self.subTest(workflow=workflow.name, flag=flag):
                    got, _err = self._run(
                        workflow, {key: self.GATE, "PULP_RELEASE_CLASS_TOKENS": flag}
                    )
                    labels = json.loads(got)
                    self.assertEqual(
                        labels,
                        ["self-hosted", "macOS", "ARM64", "pulp-build-vm", label],
                    )
                    already = json.dumps(labels)
                    again, _err = self._run(
                        workflow, {key: already, "PULP_RELEASE_CLASS_TOKENS": flag}
                    )
                    self.assertEqual(json.loads(again).count(label), 1)

    def test_opt_in_leaves_hosted_selectors_alone(self) -> None:
        for workflow, _label, _key in self.CASES:
            with self.subTest(workflow=workflow.name):
                got, _err = self._run(workflow, {"PULP_RELEASE_CLASS_TOKENS": "1"})
                self.assertEqual(json.loads(got), ["macos-15"])

    def test_unrecognised_value_is_ignored_with_a_notice(self) -> None:
        for workflow, _label, key in self.CASES:
            for flag in ("0", "yes", "TRUE", " 1"):
                with self.subTest(workflow=workflow.name, flag=flag):
                    got, err = self._run(
                        workflow, {key: self.GATE, "PULP_RELEASE_CLASS_TOKENS": flag}
                    )
                    self.assertEqual(json.loads(got), json.loads(self.GATE))
                    self.assertIn("::notice::PULP_RELEASE_CLASS_TOKENS", err)
                    self.assertIn("exactly '1' or 'true'", err)

    def test_shell_resolvers_check_out_the_resolver_script(self) -> None:
        for workflow in (SIGN_AND_RELEASE, RELEASE_PATH_PR_GATE):
            with self.subTest(workflow=workflow.name):
                doc = yaml.safe_load(workflow.read_text(encoding="utf-8"))
                steps = doc["jobs"]["resolve-macos-runner"]["steps"]
                self.assertTrue(str(steps[0].get("uses", "")).startswith("actions/checkout"))
                self.assertIn(
                    "tools/scripts/resolve_release_runners.py",
                    steps[0]["with"]["sparse-checkout"],
                )
        sign = yaml.safe_load(SIGN_AND_RELEASE.read_text(encoding="utf-8"))
        self.assertEqual(
            sign["jobs"]["resolve-macos-runner"]["steps"][0]["with"]["ref"],
            "${{ github.event.repository.default_branch }}",
        )


class ReleaseBuildParallelismExplicit(unittest.TestCase):
    """Every release-path `cmake --build` must carry an explicit job count.

    On the release runners nothing selects a generator, so CMake defaults to
    Unix Makefiles — and `cmake --build` with no `--parallel`/`-j` under that
    generator runs `make` with NO job flag: strictly serial. That shape
    compiled ~1,700 release TUs single-threaded (~50 min of a ~55 min leg,
    v0.806.1 logs) while build_parallelism_guard.py stayed green, because the
    guard polices unbounded and whole-machine counts — not their silent
    serial opposite. This test closes that gap for the release lanes: an
    explicit count (a variable is fine) or a governed wrapper is required on
    every build invocation in release-cli.yml and its dry-run rehearsal.
    """

    WORKFLOWS = {
        "release-cli.yml": RELEASE_CLI,
        "release-dry-run.yml": RELEASE_DRY_RUN,
    }

    @staticmethod
    def _build_invocations(text: str) -> list[str]:
        """Return each `cmake --build` invocation with continuations joined."""
        joined = text.replace("\\\n", " ")
        return [
            line.strip()
            for line in joined.splitlines()
            if "cmake --build" in line and not line.lstrip().startswith("#")
        ]

    def test_release_builds_are_never_serial(self) -> None:
        bounded = re.compile(r"(--parallel|-j)\s*\"?\S")
        for name, path in self.WORKFLOWS.items():
            self.assertTrue(path.exists(), f"missing workflow file: {path}")
            invocations = self._build_invocations(path.read_text())
            self.assertTrue(
                invocations,
                f"{name}: expected at least one `cmake --build` invocation — "
                "if the build moved elsewhere, point this test at it rather "
                "than deleting the assertion",
            )
            for line in invocations:
                if "governed-build.sh" in line:
                    continue  # the wrapper exports CMAKE_BUILD_PARALLEL_LEVEL
                self.assertRegex(
                    line,
                    bounded,
                    f"{name}: `{line}` has no --parallel/-j job count. Under "
                    "the default Unix Makefiles generator this is a SERIAL "
                    "build (make with no -j) — the exact shape that pinned "
                    "every release leg to one core. Give it an explicit "
                    "count (e.g. --parallel \"$jobs\") or route it through "
                    "tools/ci/governed-build.sh.",
                )

    def test_release_cli_builds_use_governed_build_contract(self) -> None:
        source = RELEASE_CLI.read_text(encoding="utf-8")
        build_lines = self._build_invocations(source)
        self.assertEqual(
            len(build_lines),
            3,
            "release-cli.yml should retain its CLI build plus the two SDK builds",
        )
        for line in build_lines:
            self.assertIn(
                "tools/ci/governed-build.sh cmake --build",
                line,
                f"release-cli.yml build bypasses governed parallelism: {line}",
            )
            self.assertNotRegex(
                line,
                r"(?:--parallel|-j)\s*",
                f"governed-build owns the parallelism contract: {line}",
            )
        self.assertIn(
            'PULP_BUILD_JOBS="$jobs"',
            source,
            "release-cli.yml must preserve its visible-core request as a lower cap "
            "while allowing governed-build to narrow it to the lease",
        )

    def test_release_dry_run_uses_governed_build_contract(self) -> None:
        source = RELEASE_DRY_RUN.read_text(encoding="utf-8")
        build_lines = self._build_invocations(source)
        self.assertEqual(len(build_lines), 1)
        self.assertIn(
            "tools/ci/governed-build.sh cmake --build build --config Release",
            build_lines[0],
        )
        self.assertNotIn("getconf _NPROCESSORS_ONLN", source)


class StdlibGuardStepExtractionMatchesYaml(unittest.TestCase):
    """`test_release_trailer_guard.py` reads the guard step out of the workflow
    with the stdlib only, because the ctest lane that runs it has no PyYAML and
    a guarded import there would degrade the proof into a silent skip.

    That trade is only sound while the hand-rolled reader returns exactly what a
    real YAML parse returns. This lane installs PyYAML, so it is where that can
    be checked — and it is checked against the live workflow, so a restructure
    that fools the regex fails here rather than quietly narrowing what the ctest
    exercises.
    """

    def setUp(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
        import test_release_trailer_guard

        self.module = test_release_trailer_guard

    def _yaml_guard_step_run(self) -> str:
        document = yaml.safe_load(AUTO_RELEASE.read_text(encoding="utf-8"))
        for step in document["jobs"]["tag"]["steps"]:
            if step.get("id") == "guard":
                return step["run"]
        raise AssertionError("auto-release.yml has no `guard` step")

    def test_the_two_readers_return_the_same_script(self) -> None:
        self.assertEqual(self.module._guard_step_body(), self._yaml_guard_step_run())

    def test_the_step_the_regex_finds_is_the_step_yaml_finds(self) -> None:
        """The two readers key on different things — a `name:` and an `id:` —
        so agreeing on the text is only meaningful if they agree on the step."""
        document = yaml.safe_load(AUTO_RELEASE.read_text(encoding="utf-8"))
        by_id = [s for s in document["jobs"]["tag"]["steps"] if s.get("id") == "guard"]
        self.assertEqual(len(by_id), 1)
        self.assertEqual(by_id[0].get("name"), self.module.GUARD_STEP_NAME)

    def test_a_renamed_step_raises_rather_than_extracting_nothing(self) -> None:
        """The failure that would hide a vacuous pass: returning "" quietly."""
        original = self.module.GUARD_STEP_NAME
        try:
            self.module.GUARD_STEP_NAME = "a step that does not exist"
            self.module._STEP_RE = re.compile(
                r"(?m)^(?P<indent>[ ]*)-[ ]+name:[ ]+a step that does not exist[ ]*$"
            )
            with self.assertRaises(AssertionError):
                self.module._guard_step_body()
        finally:
            self.module.GUARD_STEP_NAME = original
            self.module._STEP_RE = re.compile(
                rf"(?m)^(?P<indent>[ ]*)-[ ]+name:[ ]+{re.escape(original)}[ ]*$"
            )



SIGNING_SECRETS = (
    "MACOS_CERTIFICATE",
    "MACOS_CERTIFICATE_PWD",
    "KEYCHAIN_PASSWORD",
    "SIGNING_IDENTITY",
)
NOTARY_SECRETS = ("APPLE_ID", "APPLE_TEAM_ID", "APPLE_PASSWORD")


def _sign_and_release_steps() -> list[dict]:
    document = yaml.safe_load(SIGN_AND_RELEASE.read_text(encoding="utf-8"))
    return document["jobs"]["build-and-sign-macos"]["steps"]


def _step(name: str) -> dict:
    matches = [s for s in _sign_and_release_steps() if s.get("name") == name]
    if len(matches) != 1:
        raise AssertionError(f"sign-and-release.yml has {len(matches)} `{name}` steps")
    return matches[0]


class SignAndReleaseSigningIsHonest(unittest.TestCase):
    """A release whose signing inputs are absent must SAY it is unsigned.

    The signing steps were guarded with `if: env.MACOS_CERTIFICATE != ''` and
    friends, where the variable was defined in the step's own `env:`. A step's
    `env:` is not in scope for its own `if:`, so every guard was false and every
    release shipped unsigned with no annotation at all. Notarization failures
    were also swallowed with `|| echo` / `stapler ... || true`.

    These tests run the real `Detect signing inputs` script out of the workflow
    under each secret configuration, so they exercise the shipped text.
    """

    def _run_detect(self, present: tuple[str, ...], policy: str | None = None):
        script = _step("Detect signing inputs")["run"]
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            output = tmp_path / "output"
            summary = tmp_path / "summary"
            env = {
                "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
                "GITHUB_OUTPUT": str(output),
                "GITHUB_STEP_SUMMARY": str(summary),
                "GITHUB_REF_NAME": "v9.9.9",
                "UNSIGNED_POLICY": policy or "mark",
            }
            for name in SIGNING_SECRETS + NOTARY_SECRETS:
                env[name] = "value" if name in present else ""
            result = subprocess.run(
                ["bash", "-e", "-c", script],
                cwd=tmp,
                env=env,
                capture_output=True,
                text=True,
            )
            outputs = {}
            if output.exists():
                for line in output.read_text().splitlines():
                    key, _, value = line.partition("=")
                    outputs[key] = value
            status_file = tmp_path / "artifacts" / "SIGNING-STATUS.txt"
            return (
                result,
                outputs,
                summary.read_text() if summary.exists() else "",
                status_file.read_text() if status_file.exists() else "",
            )

    def test_no_secrets_is_marked_unsigned_loudly_and_does_not_fail(self) -> None:
        result, outputs, summary, status_file = self._run_detect(())
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(outputs.get("status"), "unsigned")
        self.assertEqual(outputs.get("sign"), "false")
        self.assertEqual(outputs.get("notarize"), "false")
        self.assertEqual(outputs.get("artifact_suffix"), "-UNSIGNED")
        self.assertIn("::warning", result.stdout)
        self.assertIn("UNSIGNED — not codesigned or notarized", result.stdout)
        self.assertIn("UNSIGNED — not codesigned or notarized", summary)
        self.assertIn("UNSIGNED — not codesigned or notarized", status_file)

    def test_fail_policy_turns_unsigned_into_a_failure(self) -> None:
        result, outputs, _summary, _status = self._run_detect((), policy="fail")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(outputs.get("status"), "unsigned")
        self.assertIn("::error::", result.stdout)

    def test_unknown_policy_is_refused_and_names_the_fix(self) -> None:
        result, _outputs, _summary, _status = self._run_detect((), policy="ignore")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("'mark'", result.stdout)
        self.assertIn("'fail'", result.stdout)

    def test_full_configuration_signs_and_notarizes_without_a_warning(self) -> None:
        result, outputs, _summary, status_file = self._run_detect(
            SIGNING_SECRETS + NOTARY_SECRETS
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(outputs.get("status"), "signed-notarized")
        self.assertEqual(outputs.get("sign"), "true")
        self.assertEqual(outputs.get("notarize"), "true")
        self.assertEqual(outputs.get("artifact_suffix"), "")
        self.assertNotIn("::warning", result.stdout)
        self.assertNotIn("UNSIGNED", status_file)

    def test_signed_without_notary_secrets_is_marked_not_notarized(self) -> None:
        result, outputs, _summary, _status = self._run_detect(SIGNING_SECRETS)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(outputs.get("status"), "signed-not-notarized")
        self.assertEqual(outputs.get("sign"), "true")
        self.assertEqual(outputs.get("notarize"), "false")
        self.assertIn("::warning", result.stdout)

    def test_partial_signing_configuration_fails_and_names_what_is_missing(self) -> None:
        result, _outputs, _summary, _status = self._run_detect(
            ("MACOS_CERTIFICATE",) + NOTARY_SECRETS
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SIGNING_IDENTITY", result.stdout)

    def test_partial_notary_configuration_fails(self) -> None:
        result, _outputs, _summary, _status = self._run_detect(
            SIGNING_SECRETS + ("APPLE_ID",)
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("APPLE_PASSWORD", result.stdout)

    def test_notary_without_signing_fails(self) -> None:
        result, _outputs, _summary, _status = self._run_detect(NOTARY_SECRETS)
        self.assertNotEqual(result.returncode, 0)

    def test_every_detect_input_comes_from_the_secret_it_names(self) -> None:
        env = _step("Detect signing inputs")["env"]
        for name in SIGNING_SECRETS + NOTARY_SECRETS:
            self.assertEqual(env.get(name), "${{ secrets.%s }}" % name)
        self.assertIn("vars.PULP_RELEASE_UNSIGNED_POLICY", env.get("UNSIGNED_POLICY", ""))
        self.assertIn("'mark'", env.get("UNSIGNED_POLICY", ""))

    def test_detect_runs_before_any_signing_step(self) -> None:
        names = [s.get("name") for s in _sign_and_release_steps()]
        detect = names.index("Detect signing inputs")
        for gated in ("Import signing certificate", "Sign plugins", "Notarize packages"):
            self.assertLess(detect, names.index(gated))

    def test_signing_steps_are_gated_on_the_computed_decision(self) -> None:
        self.assertEqual(
            _step("Import signing certificate").get("if"),
            "steps.signing.outputs.sign == 'true'",
        )
        self.assertEqual(
            _step("Sign plugins").get("if"), "steps.signing.outputs.sign == 'true'"
        )
        self.assertEqual(
            _step("Notarize packages").get("if"),
            "steps.signing.outputs.notarize == 'true'",
        )

    def test_no_step_guard_reads_a_variable_only_its_own_env_defines(self) -> None:
        """The never-true shape: `if: env.X` where X comes from the step's `env:`."""
        for step in _sign_and_release_steps():
            guard = str(step.get("if") or "")
            for name in (step.get("env") or {}):
                self.assertNotIn(
                    f"env.{name}",
                    guard,
                    f"step `{step.get('name')}` guards on env.{name}, which its own "
                    "`env:` defines; that is never in scope for the step's `if:`.",
                )

    def test_notarize_and_staple_failures_are_not_masked(self) -> None:
        run = _step("Notarize packages")["run"]
        self.assertIn("set -euo pipefail", run)
        self.assertNotRegex(run, r"\|\|\s*(true|echo|:)")
        self.assertIn("status: Accepted", run)
        self.assertIn('xcrun stapler staple "$pkg"', run)

    def test_sign_plugins_failures_are_not_masked(self) -> None:
        run = _step("Sign plugins")["run"]
        self.assertIn("set -euo pipefail", run)
        self.assertNotRegex(run, r"codesign[^\n]*\|\|")

    def test_uploaded_artifact_name_carries_the_signing_suffix(self) -> None:
        upload = _step("Upload artifacts")
        self.assertIn("steps.signing.outputs.artifact_suffix", upload["with"]["name"])


class ReleaseRunnerVariableConsumersAreAudited(unittest.TestCase):
    """`runner_topology_check.py --mode=static` must see EVERY consumer of the
    release macOS runner variable, so a mis-set value is adjudicated for each
    workflow that dispatches on it, not only release-cli.yml."""

    VARIABLE = "PULP_RELEASE_MACOS_RUNS_ON_JSON"
    EXPECTED = {"Release CLI", "Sign and Release", "Release-path PR gate"}

    def test_static_audit_finds_all_three_consumers(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "tools" / "scripts"))
        import runner_topology_static

        found = runner_topology_static.consuming_workflows(
            self.VARIABLE, REPO_ROOT / ".github" / "workflows"
        )
        names = {name for _file, name in found}
        self.assertTrue(self.EXPECTED.issubset(names), f"found only {sorted(names)}")

    def test_static_mode_emits_a_contract_row_per_consumer(self) -> None:
        result = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools" / "scripts" / "runner_topology_check.py"),
                "--mode=static",
                "--json",
            ],
            capture_output=True,
            text=True,
            cwd=REPO_ROOT,
        )
        self.assertIn(result.returncode, (0, 1), result.stderr)
        rows = json.loads(result.stdout)["rows"]
        audited = {
            row["workflow"]
            for row in rows
            if row["variable"] == self.VARIABLE and row["source"] == "expect"
        }
        # Control: the instrument must see some row for this variable at all.
        self.assertTrue(any(row["variable"] == self.VARIABLE for row in rows))
        self.assertEqual(self.EXPECTED, audited & self.EXPECTED)


class ReleaseMatrixOverlaysImportTrustedPolicy(unittest.TestCase):
    """The dispatch and publication overlays reserialize the selected matrix."""

    WORKFLOW = REPO_ROOT / ".github/workflows/release-cli.yml"
    MATRIX = REPO_ROOT / "tools/scripts/release_product_matrix.json"

    def _overlays(self) -> list[str]:
        bodies = re.findall(
            r"<<'PY'\n(.*?)\n          PY", self.WORKFLOW.read_text(encoding="utf-8"), re.DOTALL
        )
        found = [
            textwrap.dedent(body)
            for body in bodies
            if 'selected["control_standalone_host_floor"]' in body
        ]
        self.assertEqual(len(found), 2)
        return found

    def _run(
        self, index: int, selected_text: str, authoritative_text: str | None = None
    ) -> tuple[subprocess.CompletedProcess, dict]:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            selected = root / "selected.json"
            authoritative = root / "authoritative.json"
            output = root / "output.json"
            selected.write_text(selected_text, encoding="utf-8")
            authoritative.write_text(
                authoritative_text
                if authoritative_text is not None
                else self.MATRIX.read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            args = [str(selected), str(authoritative)] + ([str(output)] if index else [])
            result = subprocess.run(
                [sys.executable, "-I", "-c", self._overlays()[index], *args],
                capture_output=True, text=True, encoding="utf-8", check=False,
            )
            produced = output if index else selected
            document = json.loads(produced.read_text(encoding="utf-8")) if result.returncode == 0 else {}
            return result, document

    def test_the_cli_ui_mode_floor_is_imported_even_when_the_source_omits_it(self) -> None:
        authoritative = json.loads(self.MATRIX.read_text(encoding="utf-8"))
        source = dict(authoritative)
        del source["cli_ui_mode_floor"]
        for index in (0, 1):
            with self.subTest(overlay=index):
                result, document = self._run(index, json.dumps(source))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(document["cli_ui_mode_floor"], authoritative["cli_ui_mode_floor"])

    def test_the_early_skip_contract_floor_is_imported_from_the_authoritative_matrix(self) -> None:
        authoritative = json.loads(self.MATRIX.read_text(encoding="utf-8"))
        source = dict(authoritative)
        source["contract_floor"] = "999999.0.0"
        for index in (0, 1):
            with self.subTest(overlay=index):
                result, document = self._run(index, json.dumps(source))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(document["contract_floor"], authoritative["contract_floor"])

    def test_repeated_keys_in_the_source_matrix_are_refused(self) -> None:
        text = self.MATRIX.read_text(encoding="utf-8")
        repeated = text.replace(
            '"platform_sdk_members":', '"platform_sdk_members": {}, "platform_sdk_members":', 1
        )
        self.assertNotEqual(repeated, text)
        for index in (0, 1):
            with self.subTest(overlay=index):
                result, _ = self._run(index, repeated)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("repeated JSON key", result.stderr)

    def test_repeated_keys_in_the_authoritative_matrix_are_refused(self) -> None:
        text = self.MATRIX.read_text(encoding="utf-8")
        floor = json.loads(text)["cli_ui_mode_floor"]
        repeated = text.replace(
            '"cli_ui_mode_floor":',
            '"cli_ui_mode_floor": "999999.0.0", "cli_ui_mode_floor":',
            1,
        )
        self.assertNotEqual(repeated, text)
        self.assertIsInstance(floor, str)
        for index in (0, 1):
            with self.subTest(overlay=index):
                result, _ = self._run(index, text, repeated)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("repeated JSON key", result.stderr)


class ReleaseDownloadStepRejectsAmbiguousLock(unittest.TestCase):
    """The SDK archive is chosen from pulp.lock before any validator runs."""

    WORKFLOW = REPO_ROOT / ".github/workflows/release-cli.yml"

    def test_repeated_lock_keys_are_refused_before_archive_selection(self) -> None:
        bodies = re.findall(
            r"<<'PY'\n(.*?)\n          PY", self.WORKFLOW.read_text(encoding="utf-8"), re.DOTALL
        )
        found = [textwrap.dedent(b) for b in bodies if "pulp-vellum-sdk-url" in b]
        self.assertEqual(len(found), 1)
        lock = (
            '{"schema": "pulp.lock.v2", "vellum": {"sdk": {"darwin-arm64": '
            '{"url": "https://e/x", "digest": "a", "digest": "b"}}}}'
        )
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "pulp.lock").write_text(lock, encoding="utf-8")
            env = dict(os.environ, RUNNER_TEMP=td)
            result = subprocess.run(
                [sys.executable, "-I", "-c", found[0], "darwin-arm64"],
                capture_output=True, text=True, encoding="utf-8", check=False,
                cwd=td, env=env,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("repeated JSON key", result.stderr)
            self.assertFalse((Path(td) / "pulp-vellum-sdk-digest").exists())


class ReleasePolicyReadersRejectRepeatedKeys(unittest.TestCase):
    """Every reader of a policy matrix in release-cli.yml refuses repeated keys."""

    WORKFLOW = REPO_ROOT / ".github/workflows/release-cli.yml"
    MATRIX = REPO_ROOT / "tools/scripts/release_product_matrix.json"

    def _repeated(self, key: str) -> str:
        text = self.MATRIX.read_text(encoding="utf-8")
        repeated = text.replace(f'"{key}":', f'"{key}": "0.0.0", "{key}":', 1)
        self.assertNotEqual(repeated, text)
        return repeated

    def _snippets(self, marker: str) -> list[str]:
        text = self.WORKFLOW.read_text(encoding="utf-8")
        bodies = re.findall(r"<<'(PY|PYCONTRACT)'\n(.*?)\n\s+\1\n", text, re.DOTALL)
        found = [textwrap.dedent(body) for _, body in bodies if marker in body]
        self.assertEqual(len(found), 1, marker)
        return found

    def _refused(self, code: str, args: list[str], *, cwd: str | None = None) -> None:
        result = subprocess.run(
            [sys.executable, "-I", "-c", code, *args],
            capture_output=True, text=True, encoding="utf-8", check=False, cwd=cwd,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("repeated JSON key", result.stderr)

    def test_the_marker_era_substitution_guard_refuses_repeated_keys(self) -> None:
        code = self._snippets("marker-era releases cannot substitute")[0]
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "m.json"
            path.write_text(self._repeated("sdk_provenance_floor"), encoding="utf-8")
            self._refused(code, [str(path)])

    def test_the_source_ui_contract_reader_refuses_repeated_keys(self) -> None:
        code = self._snippets("ui_from_vellum_platforms")[0]
        with tempfile.TemporaryDirectory() as td:
            target = Path(td) / "tools/scripts"
            target.mkdir(parents=True)
            (target / "release_product_matrix.json").write_text(
                self._repeated("ui_from_vellum_platforms"), encoding="utf-8"
            )
            self._refused(code, ["darwin-arm64"], cwd=td)

    def test_the_release_era_selector_refuses_repeated_keys(self) -> None:
        code = self._snippets('"marker-era"')[0]
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "m.json"
            path.write_text(self._repeated("sdk_provenance_floor"), encoding="utf-8")
            self._refused(code, ["1.0.0", str(path)])

    def test_the_control_floor_readers_refuse_repeated_keys(self) -> None:
        for key in ("control_broker_floor", "control_standalone_host_floor"):
            with self.subTest(key=key):
                code = self._snippets(
                    f'print(json.load(handle, object_pairs_hook=reject_repeated_keys)["{key}"])'
                )[0]
                with tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "m.json"
                    path.write_text(self._repeated(key), encoding="utf-8")
                    self._refused(code, [str(path)])

    def test_the_publication_floor_comparison_refuses_repeated_keys(self) -> None:
        text = self.WORKFLOW.read_text(encoding="utf-8")
        found = re.findall(r"python3 -c '(import json,sys; print\(json\.load[^']*)'", text)
        self.assertEqual(len(found), 1)
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "m.json"
            path.write_text(self._repeated("control_standalone_host_floor"), encoding="utf-8")
            self._refused(found[0], [str(path)])

    def test_no_policy_matrix_is_read_with_a_plain_json_load(self) -> None:
        text = self.WORKFLOW.read_text(encoding="utf-8")
        for match in re.finditer(r"json\.load\(", text):
            window = text[match.start(): match.start() + 400]
            self.assertIn("object_pairs_hook", window, window[:120])


if __name__ == "__main__":
    unittest.main(verbosity=2)
