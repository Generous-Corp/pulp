#!/usr/bin/env python3
"""Regression test for install-shipyard.sh queue-truncation repair.

Issue #534: the queue-file reset block used to
sit *after* the "already installed" short-circuit, so the documented
recovery path — "rerun the installer after Shipyard dies with
JSONDecodeError" — did not actually fire when the pinned binary was
already installed. This test exercises the script in --status mode (the
only mode that doesn't need network access) via a stubbed PULP_HOME with
a pre-populated install, and confirms that a truncated
`queue/queue.json` under the stubbed state dir is reinitialized even
though the installer reports the binary as already present.

The upstream installer is served by a stub `curl` on PATH, so the test is
offline and deterministic: it checks the wrapper's own behavior (repair the
queue, then delegate to the pinned tag's install.sh). Set
INSTALL_SHIPYARD_LIVE=1 to delegate to the real upstream install.sh instead.

It also covers the CI token preflight: under GitHub Actions the wrapper
refuses to run without GITHUB_TOKEN or SHIPYARD_GITHUB_TOKEN, while a CI run
with a token and a local run without one both proceed.

Run:
    python3 tools/scripts/test_install_shipyard_queue_repair.py
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
INSTALL_SH = REPO_ROOT / "tools/install-shipyard.sh"


# Binaries the upstream installer expects to find in place when
# SHIPYARD_SKIP_DOWNLOAD=1; it refuses to continue if any is missing.
_INSTALLED_BINARIES = ("shipyard", "shipyard-workstream-provider")

# Stand-in for upstream install.sh under SHIPYARD_SKIP_DOWNLOAD=1: confirm the
# pre-placed binaries and stop, as the real one does before its smoke test.
_STUB_UPSTREAM_INSTALLER = """#!/bin/sh
for binary in shipyard shipyard-workstream-provider; do
    if [ ! -x "$SHIPYARD_INSTALL_DIR/$binary" ]; then
        echo "SHIPYARD_SKIP_DOWNLOAD=1 but $SHIPYARD_INSTALL_DIR/$binary does not exist." >&2
        exit 1
    fi
done
echo "stub upstream installer: reused $SHIPYARD_INSTALL_DIR ($SHIPYARD_VERSION)"
"""


def _install_fixture(home: Path) -> tuple[Path, dict[str, str]]:
    """Pre-place every binary the upstream installer reuses, and build the
    environment that runs the wrapper against them offline."""
    bin_dir = home / ".local" / "bin"
    bin_dir.mkdir(parents=True)
    suffix = ".exe" if sys.platform.startswith("win") else ""
    for name in _INSTALLED_BINARIES:
        binary = bin_dir / f"{name}{suffix}"
        # Upstream's post-install smoke reads `<name> <semver>` from --version.
        binary.write_text(f"#!/bin/sh\necho '{name} 0.0.0-test'\n", encoding="utf-8")
        binary.chmod(0o755)

    env = os.environ.copy()
    path = f"{bin_dir}{os.pathsep}{env.get('PATH', '')}"
    if os.environ.get("INSTALL_SHIPYARD_LIVE") != "1":
        stub_dir = home / "stub-bin"
        stub_dir.mkdir()
        installer = stub_dir / "upstream-install.sh"
        installer.write_text(_STUB_UPSTREAM_INSTALLER, encoding="utf-8")
        curl = stub_dir / "curl"
        curl.write_text(
            f'#!/bin/sh\nprintf \'%s\\n\' "$@" >> "{stub_dir / "curl-args"}"\n'
            'out=""; while [ $# -gt 0 ]; do [ "$1" = -o ] && out="$2"; shift; done\n'
            f'if [ -n "$out" ]; then cat "{installer}" > "$out"; else cat "{installer}"; fi\n',
            encoding="utf-8",
        )
        curl.chmod(0o755)
        path = f"{stub_dir}{os.pathsep}{path}"
    _wrapper_tree(home, installer_text=None if os.environ.get("INSTALL_SHIPYARD_LIVE") == "1"
                  else _STUB_UPSTREAM_INSTALLER)
    env["HOME"] = str(home)
    env["PATH"] = path
    env["SHIPYARD_INSTALL_DIR"] = str(bin_dir)
    env["SHIPYARD_SKIP_DOWNLOAD"] = "1"
    env["SHIPYARD_SKIP_SMOKE"] = "1"
    # Unset XDG_STATE_HOME so Linux path falls back to ~/.local/state.
    env.pop("XDG_STATE_HOME", None)
    # Each test states its own CI/token context; inheriting the runner's would
    # make the outcome depend on where the suite happens to run.
    for name in ("GITHUB_ACTIONS", "GITHUB_TOKEN", "SHIPYARD_GITHUB_TOKEN"):
        env.pop(name, None)
    return bin_dir, env


def _wrapper_tree(home: Path, installer_text: str | None) -> Path:
    """A copy of the wrapper next to its pin files. Offline, install.sh's pinned
    digest is the stub's, since the wrapper refuses an installer that differs."""
    import hashlib

    tools = home / "tree" / "tools"
    (tools / "toolchain").mkdir(parents=True, exist_ok=True)
    (tools / "install-shipyard.sh").write_bytes(INSTALL_SH.read_bytes())
    (tools / "shipyard.toml").write_bytes((REPO_ROOT / "tools/shipyard.toml").read_bytes())
    sums = (REPO_ROOT / "tools/toolchain/shipyard.sha256").read_text(encoding="utf-8")
    if installer_text is not None:
        digest = hashlib.sha256(installer_text.encode("utf-8")).hexdigest()
        sums = "".join(line for line in sums.splitlines(keepends=True) if not line.endswith("  install.sh\n"))
        sums += f"{digest}  install.sh\n"
    (tools / "toolchain/shipyard.sha256").write_text(sums, encoding="utf-8")
    return tools / "install-shipyard.sh"


def _stub_state_dir(home: Path) -> Path:
    """Return the platform-specific Shipyard state dir under a fake HOME."""
    if sys.platform == "darwin":
        return home / "Library" / "Application Support" / "shipyard"
    if sys.platform.startswith("win"):
        return home / "AppData" / "Local" / "shipyard"
    return home / ".local" / "state" / "shipyard"


class InstallShipyardQueueRepair(unittest.TestCase):
    """#534: queue repair must run before the already-installed early exit."""

    def _run_install(self, env: dict[str, str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(Path(env["HOME"]) / "tree/tools/install-shipyard.sh")],
            env=env,
            capture_output=True,
            text=True, encoding="utf-8",
            check=False,
        )

    def test_queue_repaired_even_when_already_installed(self) -> None:
        """Truncated queue.json gets repaired on the already-installed path."""
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)

            # Pre-populate the upstream installer's canonical destination
            # and ask it to reuse those binaries, so the wrapper is proven to
            # repair queue.json before delegating to Shipyard's installer.
            _bin_dir, env = _install_fixture(home)

            # Write a truncated (zero-byte) queue file under the stubbed
            # state dir to simulate the #528 recovery scenario.
            state_dir = _stub_state_dir(home)
            queue_file = state_dir / "queue" / "queue.json"
            queue_file.parent.mkdir(parents=True)
            queue_file.touch()
            self.assertEqual(queue_file.stat().st_size, 0)

            result = self._run_install(env)
            self.assertEqual(
                result.returncode, 0,
                msg=f"installer failed: stdout={result.stdout} stderr={result.stderr}",
            )

            # The queue file must now contain the reinitialized JSON even
            # though the script took the "already installed" short-circuit.
            body = queue_file.read_text(encoding="utf-8")
            self.assertIn("jobs", body,
                          msg=f"queue file was not repaired; contents: {body!r}")
            self.assertIn("→ Shipyard queue file is empty — reinitializing",
                          result.stdout)
            if os.environ.get("INSTALL_SHIPYARD_LIVE") != "1":
                # Delegated to the pinned tag's installer, not main's.
                requested = (home / "stub-bin" / "curl-args").read_text(encoding="utf-8")
                self.assertRegex(
                    requested,
                    r"https://raw\.githubusercontent\.com/danielraffel/Shipyard/refs/tags/v[0-9.]+/install\.sh",
                )
                self.assertIn("stub upstream installer: reused", result.stdout)

    def test_healthy_queue_file_is_untouched(self) -> None:
        """A non-empty queue file must NOT be overwritten."""
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            _bin_dir, env = _install_fixture(home)

            state_dir = _stub_state_dir(home)
            queue_file = state_dir / "queue" / "queue.json"
            queue_file.parent.mkdir(parents=True)
            original = '{"jobs": [{"id": "abc", "status": "running"}]}'
            queue_file.write_text(original, encoding="utf-8")

            result = self._run_install(env)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(queue_file.read_text(encoding="utf-8"), original,
                             msg="installer clobbered a healthy queue.json")


class InstallShipyardCiTokenPreflight(unittest.TestCase):
    """Under GitHub Actions the wrapper requires a token for the API lookup."""

    def _run(self, extra: dict[str, str]) -> tuple[subprocess.CompletedProcess[str], Path]:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        home = Path(tmp.name)
        _bin_dir, env = _install_fixture(home)
        env.update(extra)
        result = subprocess.run(
            ["bash", str(home / "tree/tools/install-shipyard.sh")],
            env=env, capture_output=True, text=True, encoding="utf-8", check=False,
        )
        return result, home

    def test_ci_without_token_refuses_before_any_download(self) -> None:
        result, home = self._run({"GITHUB_ACTIONS": "true"})
        self.assertEqual(result.returncode, 1, msg=result.stdout + result.stderr)
        self.assertIn("running under GitHub Actions without a token", result.stderr)
        self.assertIn("GITHUB_TOKEN: ${{ github.token }}", result.stderr)
        self.assertNotIn("stub upstream installer", result.stdout)
        if os.environ.get("INSTALL_SHIPYARD_LIVE") != "1":
            self.assertFalse((home / "stub-bin" / "curl-args").exists(),
                             msg="refusal must happen before the installer is fetched")

    def test_ci_with_empty_token_refuses(self) -> None:
        result, _home = self._run({"GITHUB_ACTIONS": "true", "GITHUB_TOKEN": ""})
        self.assertEqual(result.returncode, 1)

    def test_ci_with_either_token_proceeds(self) -> None:
        for var in ("GITHUB_TOKEN", "SHIPYARD_GITHUB_TOKEN"):
            with self.subTest(var=var):
                result, _home = self._run({"GITHUB_ACTIONS": "true", var: "test-token"})
                self.assertEqual(result.returncode, 0, msg=result.stdout + result.stderr)
                if os.environ.get("INSTALL_SHIPYARD_LIVE") != "1":
                    self.assertIn("stub upstream installer: reused", result.stdout)

    def test_local_without_token_proceeds(self) -> None:
        result, _home = self._run({})
        self.assertEqual(result.returncode, 0, msg=result.stdout + result.stderr)
        if os.environ.get("INSTALL_SHIPYARD_LIVE") != "1":
            self.assertIn("stub upstream installer: reused", result.stdout)


_ASSET = b"pinned shipyard linux-x64 binary\n"
_PROVIDER = b"pinned provider linux-x64 binary\n"


def _sha(data: bytes) -> str:
    import hashlib

    return hashlib.sha256(data).hexdigest()


@unittest.skipIf(sys.platform.startswith("win"), "the stubs are POSIX shell scripts")
class InstallShipyardVerifiesDigests(unittest.TestCase):
    """The wrapper refuses a release asset whose sha256 differs from the pin,
    before the upstream installer runs, and refuses an installed binary that is
    not the verified one. Runs as a Linux x64 host through a stub `uname`."""

    def _tree(self, root: Path, *, sums: dict[str, str], installed: bytes,
              previous: bytes | None = None, installer_body: str | None = None) -> dict[str, str]:
        tools = root / "tools"
        (tools / "toolchain").mkdir(parents=True)
        (tools / "install-shipyard.sh").write_bytes(INSTALL_SH.read_bytes())
        (tools / "shipyard.toml").write_text(
            '[shipyard]\nversion = "v9.9.9"\nrepo = "example/Shipyard"\n', encoding="utf-8")
        stub = root / "stub"
        stub.mkdir()
        assets = root / "assets"
        assets.mkdir()
        (assets / "shipyard-linux-x64").write_bytes(_ASSET)
        (assets / "shipyard-workstream-provider-linux-x64").write_bytes(_PROVIDER)
        (root / "installed").write_bytes(installed)
        installer = stub / "upstream-install.sh"
        installer.write_text(installer_body or (
            "#!/bin/sh\nmkdir -p \"$SHIPYARD_INSTALL_DIR\"\n"
            f"cp \"{root / 'installed'}\" \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
            f"cp \"{assets / 'shipyard-workstream-provider-linux-x64'}\" \"$SHIPYARD_INSTALL_DIR/shipyard-workstream-provider\"\n"
            "echo 'stub upstream installer: ran'\n"), encoding="utf-8")
        (stub / "other-install.sh").write_text("#!/bin/sh\necho 'UNVERIFIED installer ran'\n", encoding="utf-8")
        sums = dict(sums)
        sums.setdefault("install.sh", _sha(installer.read_bytes()))
        (tools / "toolchain/shipyard.sha256").write_text(
            "# generated\n" + "".join(f"{sha}  {name}\n" for name, sha in sums.items()), encoding="utf-8")
        # Release downloads are served from `assets`, the installer from the stub.
        (stub / "curl").write_text(
            "#!/bin/sh\n"
            f'printf "%s\\n" "$*" >> "{root / "curl-args"}"\n'
            'out=""; url=""\n'
            'while [ $# -gt 0 ]; do case "$1" in -o) out="$2"; shift 2;; -*) shift;; *) url="$1"; shift;; esac; done\n'
            'case "$url" in\n'
            f'  */releases/download/*) cp "{assets}/$(basename "$url")" "$out" ;;\n'
            # A second fetch of install.sh is served a different script: only
            # the verified first download may ever run.
            f'  *install.sh) src="{installer}"; [ -e "{root / "served"}" ] && src="{stub / "other-install.sh"}"; '
            f': > "{root / "served"}"; if [ -n "$out" ]; then cat "$src" > "$out"; else cat "$src"; fi ;;\n'
            '  *) exit 22 ;;\n'
            'esac\n', encoding="utf-8")
        (stub / "uname").write_text(
            '#!/bin/sh\ncase "$1" in -s) echo Linux;; -m) echo x86_64;; *) echo Linux;; esac\n', encoding="utf-8")
        for name in ("curl", "uname"):
            (stub / name).chmod(0o755)
        home = root / "home"
        home.mkdir()
        if previous is not None:
            (home / "bin").mkdir()
            (home / "bin/shipyard").write_bytes(previous)
        env = {k: v for k, v in os.environ.items() if k not in ("GITHUB_ACTIONS", "GITHUB_TOKEN", "SHIPYARD_GITHUB_TOKEN", "SHIPYARD_SKIP_DOWNLOAD")}
        env.update({"HOME": str(home), "PATH": f"{stub}{os.pathsep}{env.get('PATH', '')}",
                    "SHIPYARD_INSTALL_DIR": str(home / "bin")})
        env.pop("XDG_STATE_HOME", None)
        return env

    def _run(self, root: Path, env: dict[str, str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["bash", "-c", 'export INSTALL_TEST_PID=$$; exec bash "$1"',
                               "fixture", str(root / "tools/install-shipyard.sh")], env=env,
                              capture_output=True, text=True, encoding="utf-8", check=False)

    def pinned(self) -> dict[str, str]:
        return {"shipyard-linux-x64": _sha(_ASSET), "shipyard-workstream-provider-linux-x64": _sha(_PROVIDER)}

    def test_pinned_assets_install(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            result = self._run(root, self._tree(root, sums=self.pinned(), installed=_ASSET))
            self.assertEqual(0, result.returncode, result.stdout + result.stderr)
            self.assertIn("Verified shipyard-linux-x64 shipyard-workstream-provider-linux-x64", result.stdout)
            self.assertIn("stub upstream installer: ran", result.stdout)
            self.assertNotIn("UNVERIFIED installer ran", result.stdout)
            args = (root / "curl-args").read_text(encoding="utf-8")
            self.assertIn("https://github.com/example/Shipyard/releases/download/v9.9.9/shipyard-linux-x64", args)

    def test_replaced_asset_is_refused_before_the_installer_runs(self) -> None:
        for name in self.pinned():
            with self.subTest(asset=name), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                sums = self.pinned()
                sums[name] = "0" * 64
                result = self._run(root, self._tree(root, sums=sums, installed=_ASSET))
                self.assertEqual(2, result.returncode, result.stdout + result.stderr)
                self.assertIn(f"/{name} does not match the pin", result.stderr)
                self.assertIn("pinned sha256:   " + "0" * 64, result.stderr)
                self.assertIn("generate.py --shipyard v9.9.9", result.stderr)
                self.assertNotIn("install.sh", (root / "curl-args").read_text(encoding="utf-8"))

    def test_asset_without_a_pinned_digest_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sums = self.pinned()
            del sums["shipyard-workstream-provider-linux-x64"]
            result = self._run(root, self._tree(root, sums=sums, installed=_ASSET))
            self.assertEqual(2, result.returncode)
            self.assertIn("pins no sha256 for shipyard-workstream-provider-linux-x64", result.stderr)

    def test_installed_binary_must_be_the_verified_one(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            result = self._run(root, self._tree(root, sums=self.pinned(), installed=b"swapped between downloads\n"))
            self.assertEqual(2, result.returncode, result.stdout + result.stderr)
            self.assertIn("is not the pinned Shipyard v9.9.9 binary", result.stderr)

    def test_a_mismatched_install_is_removed_and_the_previous_binary_restored(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env = self._tree(root, sums=self.pinned(), installed=b"swapped between downloads\n",
                             previous=b"the previous shipyard\n")
            result = self._run(root, env)
            self.assertEqual(2, result.returncode, result.stdout + result.stderr)
            self.assertEqual(b"the previous shipyard\n", (root / "home/bin/shipyard").read_bytes())
            # There was no previous provider, so the new one is removed too.
            self.assertFalse((root / "home/bin/shipyard-workstream-provider").exists())
            self.assertIn("restored the previous", result.stderr)

    def test_a_mismatched_first_install_leaves_nothing_on_path(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            result = self._run(root, self._tree(root, sums=self.pinned(), installed=b"swapped\n"))
            self.assertEqual(2, result.returncode)
            self.assertFalse((root / "home/bin/shipyard").exists())

    def test_nonzero_installer_restores_previous_entries_and_status(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            installer = (
                "#!/bin/sh\nmkdir -p \"$SHIPYARD_INSTALL_DIR\"\n"
                "printf 'unverified replacement\\n' > \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
                "exit 7\n"
            )
            env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                             previous=b"previous binary\n", installer_body=installer)
            result = self._run(root, env)
            self.assertEqual(7, result.returncode, result.stdout + result.stderr)
            self.assertEqual(b"previous binary\n", (root / "home/bin/shipyard").read_bytes())
            self.assertFalse((root / "home/bin/shipyard-workstream-provider").exists())

    def test_failed_install_preserves_existing_symlink_entries(self) -> None:
        installer = "#!/bin/sh\nexit 9\n"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                             previous=b"previous binary\n", installer_body=installer)
            bin_dir = Path(env["SHIPYARD_INSTALL_DIR"])
            live_target = root / "live-target"
            live_target.write_bytes(b"live target\n")
            (bin_dir / "shipyard").unlink()
            (bin_dir / "shipyard").symlink_to(live_target)
            (bin_dir / "shipyard-workstream-provider").symlink_to("missing-provider")
            result = self._run(root, env)
            self.assertEqual(9, result.returncode, result.stdout + result.stderr)
            self.assertTrue((bin_dir / "shipyard").is_symlink())
            self.assertEqual(str(live_target), os.readlink(bin_dir / "shipyard"))
            self.assertTrue((bin_dir / "shipyard-workstream-provider").is_symlink())
            self.assertEqual("missing-provider", os.readlink(bin_dir / "shipyard-workstream-provider"))

    def test_failed_verification_restores_a_live_symlink_target(self) -> None:
        for exit_status, expected_status in ((0, 2), (9, 9)):
            with self.subTest(exit_status=exit_status), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                installer = (
                    "#!/bin/sh\n"
                    "printf 'mutated through link\\n' > \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
                    "cp \"$SHIPYARD_INSTALL_DIR/shipyard\" \"$SHIPYARD_INSTALL_DIR/shipyard-workstream-provider\"\n"
                    f"exit {exit_status}\n"
                )
                env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                                 previous=b"previous binary\n", installer_body=installer)
                bin_dir = Path(env["SHIPYARD_INSTALL_DIR"])
                target = root / "live-target"
                target.write_bytes(b"previous target\n")
                (bin_dir / "shipyard").unlink()
                (bin_dir / "shipyard").symlink_to(target)

                result = self._run(root, env)

                self.assertEqual(expected_status, result.returncode,
                                 result.stdout + result.stderr)
                self.assertTrue((bin_dir / "shipyard").is_symlink())
                self.assertEqual(str(target), os.readlink(bin_dir / "shipyard"))
                self.assertEqual(b"previous target\n", target.read_bytes())

    def test_rollback_restores_a_live_link_replaced_by_a_regular_file(self) -> None:
        installer = (
            "#!/bin/sh\n"
            "rm \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
            "printf 'replacement file\\n' > \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
            "exit 9\n"
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                             previous=b"previous binary\n", installer_body=installer)
            bin_dir = Path(env["SHIPYARD_INSTALL_DIR"])
            target = root / "live-target"
            target.write_bytes(b"previous target\n")
            (bin_dir / "shipyard").unlink()
            (bin_dir / "shipyard").symlink_to(target)

            result = self._run(root, env)

            self.assertEqual(9, result.returncode, result.stdout + result.stderr)
            self.assertTrue((bin_dir / "shipyard").is_symlink())
            self.assertEqual(str(target), os.readlink(bin_dir / "shipyard"))
            self.assertEqual(b"previous target\n", target.read_bytes())

    def test_signal_during_rollback_restores_both_rollback_branches(self) -> None:
        for signal_name, branch in (("INT", "installer"), ("TERM", "installer"),
                                    ("INT", "digest"), ("TERM", "digest")):
            with self.subTest(signal=signal_name, branch=branch), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                status = 7 if branch == "installer" else 0
                installer = (
                    "#!/bin/sh\nmkdir -p \"$SHIPYARD_INSTALL_DIR\"\n"
                    "printf 'unverified replacement\\n' > \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
                    ": > \"$ROLLBACK_MARKER\"\n"
                    f"exit {status}\n"
                )
                env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                                 previous=b"previous binary\n", installer_body=installer)
                marker = root / "rollback-marker"
                sent = root / "rollback-signal-sent"
                env.update({"ROLLBACK_MARKER": str(marker), "ROLLBACK_SIGNAL": signal_name,
                            "ROLLBACK_SIGNAL_SENT": str(sent)})
                (root / "stub/rm").write_text(
                    "#!/bin/sh\n"
                    "if [ -f \"$ROLLBACK_MARKER\" ] && [ ! -f \"$ROLLBACK_SIGNAL_SENT\" ]; then\n"
                    "    : > \"$ROLLBACK_SIGNAL_SENT\"\n"
                    "    kill -$ROLLBACK_SIGNAL \"$INSTALL_TEST_PID\"\n"
                    "    exit 130\n"
                    "fi\n"
                    "exec /bin/rm \"$@\"\n",
                    encoding="utf-8",
                )
                (root / "stub/rm").chmod(0o755)
                result = self._run(root, env)
                expected = 7 if branch == "installer" else 2
                self.assertEqual(expected, result.returncode, result.stdout + result.stderr)
                self.assertEqual(b"previous binary\n", (root / "home/bin/shipyard").read_bytes())

    def test_signal_during_legacy_cleanup_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env = self._tree(root, sums=self.pinned(), installed=_ASSET)
            home = Path(env["HOME"])
            legacy = home / ".pulp/bin"
            legacy.mkdir(parents=True)
            (legacy / "shipyard").symlink_to(root / "legacy-target")
            (root / "legacy-target").write_bytes(b"legacy\n")
            (root / "stub/rm").write_text(
                "#!/bin/sh\n"
                "if [ \"$2\" = \"$HOME/.pulp/bin/shipyard\" ] && [ ! -f \"$HOME/signal-sent\" ]; then\n"
                "    : > \"$HOME/signal-sent\"\n"
                "    kill -INT \"$INSTALL_TEST_PID\"\n"
                "fi\n"
                "exec /bin/rm \"$@\"\n",
                encoding="utf-8",
            )
            (root / "stub/rm").chmod(0o755)
            result = self._run(root, env)
            self.assertEqual(130, result.returncode, result.stdout + result.stderr)
            self.assertFalse((legacy / "shipyard").exists())

    def test_signal_during_install_verifies_and_rolls_back(self) -> None:
        for name, code in (("INT", 130), ("TERM", 143)):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                installer = (
                    "#!/bin/sh\nmkdir -p \"$SHIPYARD_INSTALL_DIR\"\n"
                    "printf 'unverified replacement\\n' > \"$SHIPYARD_INSTALL_DIR/shipyard\"\n"
                    f"cp \"{root / 'assets/shipyard-workstream-provider-linux-x64'}\" "
                    "\"$SHIPYARD_INSTALL_DIR/shipyard-workstream-provider\"\n"
                    f"kill -{name} \"$INSTALL_TEST_PID\"\n"
                )
                env = self._tree(root, sums=self.pinned(), installed=_ASSET,
                                 previous=b"previous binary\n", installer_body=installer)
                result = self._run(root, env)
                self.assertEqual(code, result.returncode, result.stdout + result.stderr)
                self.assertEqual(b"previous binary\n", (root / "home/bin/shipyard").read_bytes())

    def test_a_replaced_installer_script_is_refused_before_it_runs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sums = dict(self.pinned(), **{"install.sh": "0" * 64})
            result = self._run(root, self._tree(root, sums=sums, installed=_ASSET, previous=b"old\n"))
            self.assertEqual(2, result.returncode, result.stdout + result.stderr)
            self.assertIn("install.sh does not match the pin; refusing to run it", result.stderr)
            self.assertNotIn("stub upstream installer: ran", result.stdout)
            self.assertEqual(b"old\n", (root / "home/bin/shipyard").read_bytes())

    def test_the_installer_comes_from_the_pinned_repository(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self._run(root, self._tree(root, sums=self.pinned(), installed=_ASSET))
            args = (root / "curl-args").read_text(encoding="utf-8")
            self.assertIn("https://raw.githubusercontent.com/example/Shipyard/refs/tags/v9.9.9/install.sh", args)


@unittest.skipIf(sys.platform.startswith("win"), "the stubs are POSIX shell scripts")
class InstallShipyardRetriesTransientDownloads(unittest.TestCase):
    """The asset verifier retries transient curl failures without publishing partial files."""

    def _tree(self, root: Path, outcomes: list[str]) -> tuple[dict[str, str], Path]:
        tools = root / "tools"
        (tools / "toolchain").mkdir(parents=True)
        (tools / "install-shipyard.sh").write_bytes(INSTALL_SH.read_bytes())
        (tools / "shipyard.toml").write_text(
            '[shipyard]\nversion = "v9.9.9"\nrepo = "example/Shipyard"\n',
            encoding="utf-8",
        )
        assets = root / "assets"
        assets.mkdir()
        asset = b"pinned shipyard linux-x64 binary\n"
        provider = b"pinned provider linux-x64 binary\n"
        (assets / "shipyard-linux-x64").write_bytes(asset)
        (assets / "shipyard-workstream-provider-linux-x64").write_bytes(provider)
        installer = root / "upstream-install.sh"
        installer.write_text(
            "#!/bin/sh\n"
            'mkdir -p "$SHIPYARD_INSTALL_DIR"\n'
            f'cp "{assets / "shipyard-linux-x64"}" "$SHIPYARD_INSTALL_DIR/shipyard"\n'
            f'cp "{assets / "shipyard-workstream-provider-linux-x64"}" '
            '"$SHIPYARD_INSTALL_DIR/shipyard-workstream-provider"\n',
            encoding="utf-8",
        )
        installer.chmod(0o755)
        import hashlib

        sums = (
            "# generated\n"
            f"{hashlib.sha256(asset).hexdigest()}  shipyard-linux-x64\n"
            f"{hashlib.sha256(provider).hexdigest()}  shipyard-workstream-provider-linux-x64\n"
            f"{hashlib.sha256(installer.read_bytes()).hexdigest()}  install.sh\n"
        )
        (tools / "toolchain/shipyard.sha256").write_text(sums, encoding="utf-8")
        (root / "outcomes").write_text("\n".join(outcomes) + "\n", encoding="utf-8")
        stub = root / "stub"
        stub.mkdir()
        (root / "clock").write_text("0", encoding="utf-8")
        (stub / "curl").write_text(
            f"#!{sys.executable}\n" + r'''import os, signal, sys
from pathlib import Path
root = Path(__file__).resolve().parent.parent
args = sys.argv[1:]
out = Path(args[args.index("-o") + 1])
url = args[-1]
if "/releases/download/" not in url:
    out.write_bytes((root / "upstream-install.sh").read_bytes())
    sys.exit(0)
with (root / "curl-args").open("a") as log:
    log.write(" ".join(args) + "\n")
with (root / "temporary-paths").open("a") as log:
    log.write(str(out) + "\n")
if out.exists():
    (root / "temporary-present").touch()
if Path(str(out).removesuffix(".download")).exists():
    (root / "destination-present").touch()
status, http, elapsed = 0, "200", 0
if url.endswith("/shipyard-linux-x64"):
    count_file = root / "count"
    count = int(count_file.read_text(encoding="utf-8")) + 1 if count_file.exists() else 1
    count_file.write_text(str(count), encoding="utf-8")
    outcomes = (root / "outcomes").read_text(encoding="utf-8").splitlines()
    outcome = outcomes[count - 1] if count <= len(outcomes) else "503"
    if ":" in outcome:
        status, http, elapsed = outcome.split(":")
        status, elapsed = int(status), int(elapsed)
    elif outcome in ("TERM", "INT"):
        out.write_text("partial", encoding="utf-8")
        os.kill(int(os.environ["INSTALL_TEST_PID"]), getattr(signal, "SIG" + outcome))
        sys.exit(28)
    else:
        status, http = {"200": (0, "200"), "000": (7, "000"),
                        "28": (28, "200")}.get(outcome, (22, outcome))
clock = root / "clock"
clock.write_text(str(int(clock.read_text(encoding="utf-8")) + elapsed), encoding="utf-8")
out.write_bytes((root / "assets" / url.rsplit("/", 1)[1]).read_bytes()
               if status == 0 else b"partial")
print(http, end="")
sys.exit(status)
''', encoding="utf-8",
        )
        (stub / "curl").chmod(0o755)
        (stub / "uname").write_text(
            '#!/bin/sh\ncase "$1" in -s) echo Linux;; -m) echo x86_64;; esac\n',
            encoding="utf-8",
        )
        (stub / "uname").chmod(0o755)
        (stub / "sleep").write_text(
            f"#!{sys.executable}\n" + r'''import sys
from pathlib import Path
root = Path(__file__).resolve().parent.parent
with (root / "sleeps").open("a") as log:
    log.write(sys.argv[1] + "\n")
clock = root / "clock"
extra = int((root / "sleep-extra").read_text(encoding="utf-8")) if (root / "sleep-extra").exists() else 0
clock.write_text(str(int(clock.read_text(encoding="utf-8")) + int(sys.argv[1]) + extra), encoding="utf-8")
''', encoding="utf-8",
        )
        (stub / "sleep").chmod(0o755)
        (stub / "date").write_text(
            f'#!/bin/sh\ncat "{root / "clock"}"\n', encoding="utf-8",
        )
        (stub / "date").chmod(0o755)
        home = root / "home"
        home.mkdir()
        (root / "tmp").mkdir()
        env = {k: v for k, v in os.environ.items()
               if k not in ("GITHUB_ACTIONS", "GITHUB_TOKEN", "SHIPYARD_GITHUB_TOKEN", "SHIPYARD_SKIP_DOWNLOAD")}
        env.update({"HOME": str(home), "PATH": f"{stub}{os.pathsep}{env.get('PATH', '')}",
                    "SHIPYARD_INSTALL_DIR": str(home / "bin"), "TMPDIR": str(root / "tmp")})
        env.pop("XDG_STATE_HOME", None)
        return env, root

    def _run(self, root: Path, outcomes: list[str], sleep_extra: int = 0) -> tuple[subprocess.CompletedProcess[str], Path]:
        env, fixture = self._tree(root, outcomes)
        (root / "sleep-extra").write_text(str(sleep_extra), encoding="utf-8")
        result = subprocess.run(["bash", "-c", 'export INSTALL_TEST_PID=$$; exec bash "$1"',
                                 "fixture", str(root / "tools/install-shipyard.sh")], env=env,
                                capture_output=True, text=True, encoding="utf-8", check=False)
        return result, fixture

    def test_transient_http_failures_retry_and_succeed(self) -> None:
        for outcomes in (("503", "200"), ("429", "200"), ("000", "200"), ("28", "200")):
            with self.subTest(outcomes=outcomes), tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), list(outcomes))
                self.assertEqual(0, result.returncode, result.stdout + result.stderr)
                self.assertEqual("2", (root / "count").read_text(encoding="utf-8"))
                self.assertFalse((root / "destination-present").exists())

    def test_a_slow_download_is_limited_by_stalling_and_not_by_a_short_total_time(self) -> None:
        # 55 MB at 100 KB/s takes about nine minutes.
        calls = re.findall(r"curl -fsSL [^\n]*--connect-timeout[^\n]*", INSTALL_SH.read_text(encoding="utf-8"))
        self.assertEqual(1, len(calls), calls)
        self.assertRegex(calls[0], r"--speed-limit \d+ --speed-time \d+")
        with tempfile.TemporaryDirectory() as td:
            result, root = self._run(Path(td), ["200"])
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertIn('--max-time 600 ', (root / "curl-args").read_text(encoding="utf-8"))

    def test_terminal_http_failure_is_not_retried_and_leaves_no_destination(self) -> None:
        for outcome in ("404", "503"):
            with self.subTest(outcome=outcome), tempfile.TemporaryDirectory() as td:
                attempts = [outcome] if outcome == "404" else [outcome] * 5
                result, root = self._run(Path(td), attempts)
                self.assertEqual(2, result.returncode)
                self.assertEqual(str(len(attempts)), (root / "count").read_text(encoding="utf-8"))
                self.assertFalse((root / "destination-present").exists())
                self.assertFalse((root / "home/bin").exists())

    def assert_clean(self, root: Path) -> None:
        self.assertFalse((root / "temporary-present").exists())
        self.assertFalse((root / "destination-present").exists())
        for name in (root / "temporary-paths").read_text(encoding="utf-8").splitlines():
            self.assertFalse(Path(name).exists(), name)
            self.assertFalse(Path(name).parent.exists(), name)

    def test_retry_classification(self) -> None:
        for status in (5, 6, 7, 16, 18, 28, 52, 55, 56, 92, 1, 3, 23, 35, 60, 77):
            for http in ("000", "", "200", "503"):
                with self.subTest(status=status, http=http), tempfile.TemporaryDirectory() as td:
                    result, root = self._run(Path(td), [f"{status}:{http}:0", "200"])
                    retry = status in (5, 6, 7, 16, 18, 28, 52, 55, 56, 92)
                    self.assertEqual(0 if retry else 2, result.returncode, result.stderr)
                    self.assertEqual("2" if retry else "1", (root / "count").read_text(encoding="utf-8"))
                    self.assertEqual(retry, (root / "home/bin").exists())
                    self.assert_clean(root)
        for http in ("000", "", "404", "429", "500", "599", "600"):
            with self.subTest(http=http), tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), [f"22:{http}:0", "200"])
                retry = http in ("429", "500", "599")
                self.assertEqual(0 if retry else 2, result.returncode, result.stderr)
                self.assertEqual("2" if retry else "1", (root / "count").read_text(encoding="utf-8"))
                self.assert_clean(root)

    def test_slow_stall_and_backoff(self) -> None:
        for duration in (120, 600):
            with self.subTest(duration=duration), tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), [f"28:200:{duration}"] * 4 + ["200"])
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual("5", (root / "count").read_text(encoding="utf-8"))
                self.assertEqual("1\n2\n4\n8\n", (root / "sleeps").read_text(encoding="utf-8"))
                self.assert_clean(root)

    def test_total_budget(self) -> None:
        for duration, count, sleeps, limit in ((3013, "2", "1\n", 1),
                                                (3014, "1", "", 600),
                                                (3015, "1", "", 600)):
            with self.subTest(duration=duration), tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), [f"28:200:{duration}", "28:200:1"])
                self.assertEqual(2, result.returncode, result.stderr)
                self.assertEqual(count, (root / "count").read_text(encoding="utf-8"))
                actual = (root / "sleeps").read_text(encoding="utf-8") if (root / "sleeps").exists() else ""
                self.assertEqual(sleeps, actual)
                self.assertIn(f"--max-time {limit} ", (root / "curl-args").read_text(encoding="utf-8"))
                self.assert_clean(root)

    def test_deadline_rechecked_after_sleep(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            result, root = self._run(Path(td), ["28", "200"], sleep_extra=3014)
            self.assertEqual(2, result.returncode, result.stderr)
            self.assertEqual("1", (root / "count").read_text(encoding="utf-8"))
            self.assertEqual("1\n", (root / "sleeps").read_text(encoding="utf-8"))
            self.assert_clean(root)

    def test_cleanup_on_failure_success_and_signal(self) -> None:
        for outcomes, code in ((["28:200:600"] * 5, 2), (["503"] * 5, 2), (["404"], 2), (["200"], 0),
                               (["TERM"], 143), (["INT"], 130)):
            with self.subTest(outcomes=outcomes), tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), outcomes)
                self.assertEqual(code, result.returncode, result.stderr)
                if outcomes == ["28:200:600"] * 5:
                    self.assertEqual("3015", (root / "clock").read_text(encoding="utf-8"))
                    self.assertEqual("1\n2\n4\n8\n", (root / "sleeps").read_text(encoding="utf-8"))
                self.assertEqual(code == 0, (root / "home/bin").exists())
                self.assert_clean(root)

    def test_parent_skip_download_does_not_skip_fixture(self) -> None:
        from unittest.mock import patch
        with patch.dict(os.environ, {"SHIPYARD_SKIP_DOWNLOAD": "1"}):
            with tempfile.TemporaryDirectory() as td:
                result, root = self._run(Path(td), ["200"])
                self.assertEqual(0, result.returncode, result.stderr)
                self.assertEqual("1", (root / "count").read_text(encoding="utf-8"))

    def test_publication_failure_is_a_download_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            env, _ = self._tree(root, ["200"])
            (root / "stub/mv").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
            (root / "stub/mv").chmod(0o755)
            result = subprocess.run(["bash", str(root / "tools/install-shipyard.sh")],
                                    env=env, capture_output=True, text=True, encoding="utf-8", check=False)
            self.assertEqual(2, result.returncode)
            self.assertIn("could not download", result.stderr)
            self.assertNotIn("does not match the pin", result.stderr)
            self.assertFalse((root / "home/bin").exists())
            self.assert_clean(root)


if __name__ == "__main__":
    unittest.main()
