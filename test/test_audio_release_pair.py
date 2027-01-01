"""Exercise the CLI and stdio MCP from a private, release-style bin directory."""

import hashlib
import json
import os
from pathlib import Path
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import wave

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools" / "scripts"))
import process_liveness  # noqa: E402

TOOLS = ()
COMPARE = ["audio", "validate", "compare", "a.wav", "b.wav", "--mode"]
ARGS = dict(operation="compare", reference="a.wav", file="b.wav", tolerance=-60)
FAKE_VERSION = "0.1.2"
INSTALLER = Path(__file__).resolve().parents[1] / "tools" / "install" / "install.sh"


class AudioRelease(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name).resolve()
        self.bin = self.home / "Pulp's tools" / "bin"
        self.bin.mkdir(parents=True)
        self.cli, self.cpp, self.mcp = (self.bin / tool.name for tool in TOOLS)
        for tool in TOOLS:
            shutil.copy2(tool, self.bin)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("PULP_")}
        self.env.update(HOME=str(self.home), PULP_HOME=str(self.home), TMPDIR=str(self.home),
                        PATH=str(self.home), PULP_AUDIO_DEVICE="null", PULP_NO_UPDATE_CHECK="1",
                        PULP_UPDATE_CHECK_DISABLED="1")
        self.marker = self.home / "invoked"
        self.version = self.run_cli("--version").stdout.strip()
        self.assertRegex(self.version, r"^\d+\.\d+\.\d+$")
        for name, frame in (("a.wav", 5), ("b.wav", 12), ("quiet.wav", None)):
            samples = [0] * 4096
            if frame is not None:
                samples[frame] = 16384
            with wave.open(str(self.home / name), "wb") as w:
                w.setparams((1, 2, 48000, 0, "NONE", ""))
                w.writeframes(struct.pack("<4096h", *samples))

    def run_cli(self, *args, command=None, request=None):
        return subprocess.run([command or self.cli, *args], env=self.env, cwd=self.home,
                              input=request, capture_output=True, timeout=22, text=True,
                              encoding="utf-8")

    def request(self, args, tool):
        msg = dict(jsonrpc="2.0", id=1, method="tools/call", params=dict(name=tool, arguments=args))
        q = self.run_cli(command=self.mcp, request=json.dumps(msg) + "\n")
        self.assertEqual(q.returncode, 0, q.stderr)
        return json.loads(q.stdout)["result"]

    def call(self, args, tool="pulp_audio_validate"):
        reply = self.request(args, tool)
        doc = reply["structuredContent"]
        self.assertEqual(reply.get("isError", False), doc.get("exit_code") != 0)
        self.assertEqual(json.loads(reply["content"][0]["text"]), doc)
        return doc

    @unittest.skipUnless(os.name == "posix", "uses shell argument quoting and a curl trap")
    def test_native_upgrade_discovery_and_repair(self):
        # Version skew must never let the direct engine install over a launcher.
        curl = self.home / "curl"
        curl.write_text('#!/bin/sh\necho attempted >> "$HOME/invoked"\nexit 91\n', encoding="utf-8")
        curl.chmod(0o700)
        cache = self.home / "update-cache.json"
        cache.write_text(json.dumps(dict(schema=1, last_check_epoch_sec=int(time.time()),
                                         latest_version=self.version, release_notes_url="")), encoding="utf-8")
        (self.home / "pending-upgrade").write_text(
            json.dumps(dict(version=self.version, staged_at=1, binary="")), encoding="utf-8")
        (self.bin / (self.cpp.name + ".pulp.old")).write_bytes(b"previous engine")
        self.env["PULP_USE_CPP"] = "1"
        self.env["PULP_UPGRADE_INSTALL_DRY_RUN"] = "1"
        install = ["upgrade", "--install", "--to", self.version]
        before = self.install_snapshot()
        for command in (self.cpp, self.cli):
            for options in [("--json",), ("--check-only", "--json")]:
                q = self.run_cli("--no-color", "--no-color", "upgrade", *options, "--no-color",
                                 command=command)
                self.assertEqual((q.returncode, q.stderr), (0, ""), q)
                self.assertEqual(json.loads(q.stdout),
                                 dict(source="disabled", installed=self.version, latest="",
                                      is_newer=False, release_notes_url=""))
            q = self.run_cli("upgrade", "--install", "bad", command=command)
            self.assertEqual(q.returncode, 2, q)
            self.assertNotIn("If the Rust launcher works", q.stderr)
        # A forced rollback still reaches the Rust parser and its disabled-install guard.
        q = self.run_cli(*install, "--json")
        self.assertEqual(q.returncode, 0, q)
        self.assertEqual(json.loads(q.stdout)["source"], "disabled")
        q = self.run_cli(*install, command=self.cpp)
        self.assertEqual(q.returncode, 2, q)
        self.assertIn("PULP_UPDATE_CHECK_DISABLED", q.stderr)
        self.assertNotIn("If the Rust launcher works", q.stderr)
        del self.env["PULP_UPDATE_CHECK_DISABLED"]
        q = self.run_cli("upgrade", "--check-only", "--json", command=self.cpp)
        self.assertEqual((q.returncode, q.stderr), (0, ""), q)
        self.assertEqual(json.loads(q.stdout)["source"], "cache")
        q = self.run_cli(*install, command=self.cpp)
        self.assertEqual(q.returncode, 2, q)
        self.assertIn("If the Rust launcher works, run: pulp " + " ".join(install), q.stderr)
        repair = ["curl", "-fsSL", "https://www.generouscorp.com/pulp/install.sh", "|", "sh",
                  "-s", "--", "--dir=" + str(self.bin)]
        printed = q.stderr.splitlines()[-1]
        self.assertEqual(shlex.split(printed), repair + ["--version=" + self.version])
        self.assertEqual(self.install_snapshot(), before)
        # An older neighbouring tool may change state even for a version query.
        self.cli.rename(self.home / self.cli.name)
        self.cli.write_text('#!/bin/sh\necho started >> "$HOME/starts"\nexit 92\n', encoding="utf-8")
        self.cli.chmod(0o700)
        before = self.install_snapshot()
        for options in [(), ("--json",), ("--check-only",), ("--notes",), ("--install",)]:
            q = self.run_cli("upgrade", *options, command=self.cpp)
            self.assertEqual(q.returncode, 2 if "--install" in options else 0, q)
            if "--install" in options:
                self.assertEqual(shlex.split(q.stderr.splitlines()[-1]), repair)
            self.assertEqual(self.install_snapshot(), before)
        self.assertEqual(self.run_cli("--version").returncode, 92)
        self.assertEqual((self.home / "starts").read_text(encoding="utf-8"), "started\n")
        self.assertFalse(self.marker.exists())
        self.assertEqual(self.run_cli(command=curl).returncode, 91)
        self.assertTrue(self.marker.is_file())
        # Run the printed line through the real installer; only its downloads are trapped.
        self.marker.unlink()
        curl.write_text('#!/bin/sh\ncase "$*" in *pulp/install.sh) exec cat "$INSTALLER" ;; esac\n'
                        'printf "%s\\n" "$@" >> "$HOME/invoked"\nexit 91\n', encoding="utf-8")
        self.env.update(PATH=f"{self.home}:/usr/bin:/bin", INSTALLER=str(INSTALLER))
        before = self.install_snapshot()
        q = self.run_cli("-c", printed, command="/bin/sh")
        self.assertEqual(q.returncode, 1, q)
        requests = [arg for arg in self.marker.read_text(encoding="utf-8").splitlines() if "://" in arg]
        self.marker.unlink()
        self.assertEqual(len(requests), 1, requests)
        self.assertIn(f"/releases/download/v{self.version}/pulp-", requests[0])
        self.assertEqual(self.install_snapshot(), before)

    def install_snapshot(self):
        # Include file identity as well as bytes to catch replacement with an identical copy.
        return {p.relative_to(self.home): (p.stat().st_ino, hashlib.sha256(p.read_bytes()).digest()
                                           if p.is_file() else None) for p in self.home.rglob("*")}

    @unittest.skipUnless(os.name == "posix", "uses a shell delegate")
    def test_rollback_never_hands_upgrade_to_an_old_engine(self):
        self.env["PULP_USE_CPP"] = "1"
        self.cpp.unlink()
        self.cpp.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$HOME/invoked"\nexit 91\n', encoding="utf-8")
        self.cpp.chmod(0o700)
        before = self.install_snapshot()
        for options, expected in [((), 0), (("--json",), 0), (("--check-only",), 0),
                                  (("--install", "--to", self.version), 0), (("--help",), 0),
                                  (("--bad",), 2), (("--install", "bad"), 2)]:
            q = self.run_cli("--no-color", "upgrade", *options, "--no-color")
            self.assertEqual(q.returncode, expected, q)
            self.assertFalse(self.marker.exists(), q)
        self.assertEqual(self.install_snapshot(), before)
        control = self.run_cli("--no-color", "version", "check")
        self.assertEqual(control.returncode, 91, control)
        self.assertEqual(self.marker.read_text(encoding="utf-8"), "--no-color\nversion\ncheck\n")

    def test_matched(self):
        # A compatible downstream project pin is irrelevant to two standalone files.
        (self.home / "pulp.toml").write_text('sdk_version = "1.309.0"\n', encoding="utf-8")
        for mode, code in [("spectral", 0), ("null", 1)]:
            q = self.run_cli(*COMPARE, mode, "--tolerance", "-60", "--json")
            self.assertEqual(q.returncode, code, q.stderr)
            doc = json.loads(q.stdout)
            self.assertEqual(doc["exit_code"], code)
            self.assertEqual(doc.get("passed"), code == 0)
            self.assertEqual(doc, self.call(dict(ARGS, mode=mode)))
        q = self.run_cli("audio", "validate", "doctor", "quiet.wav", "--reference",
                         "quiet.wav", "--phase", "750,6000", "--json")
        self.assertEqual(q.returncode, 2, q.stdout)
        self.assertFalse(json.loads(q.stdout)["available"])

    def refusal(self, doc, launcher, companion, code):
        self.assertEqual(doc.get("exit_code"), 2, doc)
        self.assertIs(doc["available"], False)
        self.assertNotIn("passed", doc)
        for part in (code, str(launcher), str(companion), self.version):
            self.assertIn(part, doc["reason"])
        self.assertNotIn("upgrade --install", doc["reason"])
        if launcher == self.cli and "PULP_RS_CPP_BINARY" in self.env:
            self.assertIn("PULP_RS_CPP_BINARY", doc["reason"])
            return
        self.assertIn("doctor --versions --json", doc["reason"])
        if launcher == self.cli:
            self.assertIn("PULP_UPDATE_CHECK_DISABLED", doc["reason"])
        else:
            self.assertIn("Restart MCP", doc["reason"])
        if code == "version-mismatch":
            self.assertIn(FAKE_VERSION, doc["reason"])

    def checkout(self):
        for name in ("CMakeLists.txt", "tools/cli/pulp_cli.cpp"):
            path = self.home / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        (self.home / "core").mkdir()

    def versioned_checkout(self, version):
        self.checkout()
        (self.home / "CMakeLists.txt").write_text(
            f"cmake_minimum_required(VERSION 3.24)\nproject(Pulp\n    VERSION {version}\n"
            "    LANGUAGES C CXX)\n", encoding="utf-8")
        launcher = self.home / "build/pulp"
        launcher.parent.mkdir()
        launcher.write_text(
            '#!/bin/sh\nprintf "%s\\n" "$PULP_STALE_CLI_REDIRECTED" "$@" >> "$HOME/redirect"\n'
            'exit 73\n', encoding="utf-8")
        launcher.chmod(0o700)
        self.trap(self.cpp, self.version)
        return self.home / "redirect"

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_checkout_redirects_list_and_measurement(self):
        self.assertNotEqual(self.version, FAKE_VERSION)
        redirect = self.versioned_checkout(FAKE_VERSION)
        for args in (["audio", "validate", "list", "--json"], [*COMPARE, "spectral", "--json"]):
            with self.subTest(args=args):
                redirect.unlink(missing_ok=True)
                self.marker.unlink(missing_ok=True)
                q = self.run_cli(*args)
                self.assertFalse(self.marker.exists(), "engine ran before checkout handover")
                self.assertEqual(q.returncode, 73, q.stderr)
                self.assertEqual(redirect.read_text(encoding="utf-8").splitlines(), ["1", *args])

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_matching_checkout_list_is_passive(self):
        redirect = self.versioned_checkout(self.version)
        for rollback in (False, True):
            if rollback:
                self.env["PULP_USE_CPP"] = "1"
            for prefix in ([], ["--no-color"]):
                for option, code in (("--json", 0), ("--help", 0), ("--other", 1)):
                    with self.subTest(rollback=rollback, prefix=prefix, option=option):
                        redirect.unlink(missing_ok=True)
                        self.marker.unlink(missing_ok=True)
                        q = self.run_cli(*prefix, "audio", "validate", "list", option)
                        self.assertFalse(redirect.exists(), "matching checkout took over")
                        self.assertFalse(self.marker.exists(), "listing started the engine")
                        self.assertEqual(q.returncode, code, q.stderr)
                        if option == "--json":
                            self.assertIs(json.loads(q.stdout)["release_checked"], False)
                        elif option == "--help":
                            self.assertIn("list [--json]", q.stdout)

    def test_missing(self):
        self.cpp.unlink()
        q = self.run_cli(*COMPARE, "spectral", "--json")
        self.assertEqual(q.returncode, 2, q.stderr)
        self.assertTrue(q.stdout, "Missing engine must produce an unavailable report")
        self.refusal(json.loads(q.stdout), self.cli, self.cpp, "binary-missing")
        self.refusal(self.call(dict(ARGS, mode="spectral")), self.mcp, self.cpp, "binary-missing")

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_leading_flag(self):
        compare = ["--no-color", *COMPARE, "null", "--json"]
        render = ["--no-color", "audio", "render", "--plugin", "unused.clap",
                  "--duration-frames", "8", "--out", "unused.wav", "--json"]
        with self.subTest(matched=True):
            q = self.run_cli(*compare)
            self.assertEqual(q.returncode, 1, q.stderr)
            self.assertTrue(q.stdout, q.stderr)
            self.assertFalse(json.loads(q.stdout)["passed"])
        self.fake()
        for rollback in ("", "1"):
            self.env["PULP_USE_CPP"] = rollback
            for args in (compare, render):
                with self.subTest(rollback=rollback, args=args):
                    q = self.run_cli(*args)
                    self.assertEqual(q.returncode, 2, q.stdout)
                    self.refusal(json.loads(q.stdout), self.cli, self.cpp, "version-mismatch")
                    self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_diagnostics(self):
        self.fake('echo "$*" >> "$HOME/invoked"; exit 1')
        request = dict(jsonrpc="2.0", method="tools/list", id=4, params={})
        q = self.run_cli(command=self.mcp, request=json.dumps(request) + "\n")
        names = {t["name"] for t in json.loads(q.stdout)["result"]["tools"]}
        self.assertIn("pulp_audio_validate", names)
        self.assertFalse(self.marker.exists(), "Passive listing ran the measurement engine")
        self.cpp.chmod(0o600)
        for exists in [True, False]:
            if not exists:
                self.cpp.unlink()
            diag = self.run_cli("doctor", "--versions", "--json")
            self.assertEqual(diag.returncode, 0)
            self.assertIn(str(self.cpp), str(json.loads(diag.stdout)["findings"]))
            help_out = self.run_cli("audio", "validate", "--help")
            self.assertEqual(help_out.returncode, 0, help_out.stderr)
            self.assertIn("pulp doctor --versions --json", help_out.stdout)
            self.assertIn(str(self.cpp), help_out.stderr)
            q = self.run_cli(*COMPARE, "spectral", "--json")
            self.assertEqual(q.returncode, 2)
            self.assertFalse(json.loads(q.stdout)["available"])
            self.assertEqual(self.call(dict(ARGS, mode="spectral"))["exit_code"], 2)
            self.assertFalse(self.marker.exists())

    def fake(self, probe=None):
        self.cpp.unlink(missing_ok=True)
        if probe is None:
            probe = f'echo "Pulp SDK version: {FAKE_VERSION}"; exit 0'
        self.cpp.write_text(
            '#!/bin/sh\nif [ "$1" = version ]; then\n' + probe + '\nfi\n'
            'case "$*" in *--help) echo "Usage: audio"; exit 0;; esac\n'
            'echo "$*" >> "$HOME/invoked"\n'
            "echo '{\"schema_version\":1,\"exit_code\":0,\"available\":true,"
            "\"reason\":\"\",\"passed\":true}'\n", encoding="utf-8")
        self.cpp.chmod(0o700)

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_mismatch(self):
        self.fake()
        # Prove the old delegate would have returned a convincing success.
        q = self.run_cli(*COMPARE, "spectral", "--json", command=self.cpp)
        self.assertTrue(json.loads(q.stdout)["passed"])
        self.marker.unlink()
        for cmd in [COMPARE + ["spectral"], ["audio", "validate", "doctor", "a.wav", "--loudness"],
                    ["audio", "render", "--plugin", "unused.clap", "--duration-frames", "8",
                     "--out", "unused.wav"]]:
            q = self.run_cli(*cmd, "--json")
            self.assertEqual(q.returncode, 2, q.stdout)
            self.refusal(json.loads(q.stdout), self.cli, self.cpp, "version-mismatch")
        q = self.run_cli(*COMPARE, "null")
        self.assertEqual(q.returncode, 2)
        self.assertFalse(q.stdout)
        self.assertIn("version-mismatch", q.stderr)
        self.assertEqual(self.run_cli("audio", "--no-color", "validate", "compare",
                                      "a.wav", "b.wav").returncode, 2)
        self.env["PULP_USE_CPP"] = "1"
        self.assertEqual(self.run_cli(*COMPARE, "null").returncode, 2)
        self.env.pop("PULP_USE_CPP")
        self.refusal(self.call(dict(ARGS, mode="null")), self.mcp, self.cpp, "version-mismatch")
        doc = self.call(dict(plugin="unused.clap", duration_frames=8), "pulp_audio_render")
        self.refusal(doc, self.mcp, self.cpp, "version-mismatch")
        # A sibling is still an installed pair in an unusually named bin directory.
        relocated = self.home / "tools" / "cli"
        relocated.parent.mkdir()
        self.bin.rename(relocated)
        try:
            self.mcp = relocated / self.mcp.name
            self.refusal(self.call(dict(ARGS, mode="null")), self.mcp,
                         relocated / self.cpp.name, "version-mismatch")
        finally:
            relocated.rename(self.bin)
            self.mcp = self.bin / self.mcp.name
        self.assertFalse(self.marker.exists())
        self.assertFalse((self.home / "unused.wav").exists())
        q = self.run_cli("audio", "validate", "--help")
        self.assertEqual(q.returncode, 0)
        self.assertIn("Usage:", q.stdout)
        self.assertIn("version-mismatch", q.stderr)
        version = self.run_cli("--version")
        self.assertEqual(version.stdout.strip(), self.version)
        self.assertEqual(version.stderr, "")
        diag = self.run_cli("doctor", "--versions", "--json")
        self.assertEqual(diag.returncode, 0)
        self.assertIn("version-mismatch", str(json.loads(diag.stdout)["findings"]))

    @unittest.skipUnless(os.name == "posix", "uses shell argument quoting")
    def test_repair(self):
        self.fake()
        self.env["PULP_USE_CPP"] = "1"
        cli = self.run_cli(*COMPARE, "spectral", "--json")
        self.assertEqual(cli.returncode, 2, cli.stdout)
        blocked = json.loads(cli.stdout)["reason"]
        self.assertIn("PULP_UPDATE_CHECK_DISABLED", blocked)
        self.assertNotIn("upgrade --install", blocked)
        command = shlex.split(blocked.split("Check with ")[-1])
        self.assertEqual(command, ["/usr/bin/env", "-u", "PULP_USE_CPP", str(self.cli),
                                   "doctor", "--versions", "--json"])
        check = self.run_cli(*command[1:], command=command[0])
        self.assertIn("version-mismatch", str(json.loads(check.stdout)["findings"]))
        # Use only a local payload with the three tools. This cannot download
        # a release or install a service.
        payload = self.home / "payload"
        payload.mkdir()
        for tool in TOOLS:
            shutil.copy2(tool, payload)
        self.env["PULP_UPGRADE_INSTALL_TARBALL_DIR"] = str(payload)
        del self.env["PULP_UPDATE_CHECK_DISABLED"]
        q = self.run_cli(*COMPARE, "spectral", "--json")
        command = shlex.split(json.loads(q.stdout)["reason"].split("Repair with ")[-1])
        self.assertEqual(command, ["/usr/bin/env", "-u", "PULP_USE_CPP", str(self.cli),
                                   "upgrade", "--install", "--to", self.version])
        q = self.run_cli(*command[1:], command=command[0])
        self.env["PULP_UPDATE_CHECK_DISABLED"] = "1"
        self.assertEqual(q.returncode, 0, q.stderr)
        self.assertTrue(self.call(dict(ARGS, mode="spectral")).get("passed"))
        self.assertEqual(self.run_cli(*COMPARE, "null", "--tolerance", "-60").returncode, 1)
        self.assertEqual(self.env["PULP_USE_CPP"], "1")
        self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_path_and_override(self):
        self.fake()
        other = self.home / self.cpp.name
        self.cpp.rename(other)
        q = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(q.returncode, 2)
        self.refusal(json.loads(q.stdout), self.cli, self.cpp, "binary-missing")
        self.assertFalse(self.marker.exists())
        self.env["PULP_RS_CPP_BINARY"] = str(other)
        # The override must be visible, including in a retained JSON result.
        q = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(q.returncode, 0, q.stderr)
        self.assertTrue(self.marker.is_file())
        self.assertTrue(json.loads(q.stdout)["passed"])
        for part in (self.version, FAKE_VERSION, str(other)):
            self.assertIn(part, q.stdout)
            self.assertIn(part, q.stderr)
        self.env["PULP_RS_CPP_BINARY"] = str(self.cpp)
        self.fake("exit 0")
        self.marker.unlink()
        invalid = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(invalid.returncode, 2)
        self.refusal(json.loads(invalid.stdout), self.cli, self.cpp, "version-unknown")
        self.assertFalse(self.marker.exists())

    def checkout_engine(self):
        self.checkout()
        engine = self.home / "build" / "tools" / "cli" / self.cpp.name
        engine.parent.mkdir(parents=True)
        return engine

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_render_artifacts(self):
        def render(latency, code=0, forged=False):
            doc = {"release_pair": {}} if forged else {}
            metrics = {"frames": 8} if latency else dict(doc, frames=8)
            engine.write_text(
                '#!/bin/sh\nif [ "$1" = version ]; then\n'
                f'  echo "Pulp SDK version: {version}"; exit 0\nfi\n'
                'while [ "$#" -gt 0 ]; do\n  case "$1" in\n'
                f'    --manifest) echo \'{json.dumps(metrics)}\' > "$2" ;;\n'
                f'    --latency-report) echo \'{json.dumps(dict(doc, measured_samples=7))}\' > "$2" ;;\n'
                f'  esac\n  shift\ndone\nexit {code}\n', encoding="utf-8")
            engine.chmod(0o700)
            args = dict(plugin="unused.clap", duration_frames=8, latency=latency)
            reply = self.request(args, "pulp_audio_render")
            self.assertEqual(reply.get("isError", False), forged or code != 0, reply)
            return reply["structuredContent"]

        engine, version = self.cpp, self.version
        for latency in (False, True):
            with self.subTest(installed=True, latency=latency):
                self.assertNotIn("release_pair", render(latency))
                self.check_invalid_report(render(latency, forged=True))
        engine, version = self.checkout_engine(), FAKE_VERSION
        identity = dict(launcher=str(self.mcp), launcher_version=self.version,
                        companion=str(engine), companion_version=version, selection="checkout")
        for latency in (False, True):
            with self.subTest(installed=False, latency=latency):
                expected = dict(measured_samples=7) if latency else dict(frames=8)
                self.assertEqual(render(latency), dict(expected, release_pair=identity))
                self.check_invalid_report(render(latency, forged=True))
        with self.subTest(failed="metrics"):
            error = render(False, 1)["error"]
            self.assertEqual(error["exit_code"], 1)
            self.assertEqual(json.loads(error["output"].splitlines()[-1])["release_pair"], identity)
        with self.subTest(failed="latency"):
            self.assertEqual(render(True, 1), dict(measured_samples=7, release_pair=identity))

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_validation_report(self):
        # A checkout may legitimately select a different release. Neither
        # caller should turn an incomplete reply into a measured pass.
        engine = self.checkout_engine()
        self.env["PULP_RS_CPP_BINARY"] = str(engine)

        def emit(doc, code):
            engine.write_text(
                '#!/bin/sh\nif [ "$1" = version ]; then\n'
                f'  echo "Pulp SDK version: {FAKE_VERSION}"; exit 0\nfi\n'
                f'echo {shlex.quote(json.dumps(doc))}\nexit {code}\n', encoding="utf-8")
            engine.chmod(0o700)

        good = dict(schema_version=1, exit_code=0, available=True, reason="", passed=True)
        fail = dict(good, exit_code=1, passed=False, reason="outside tolerance")
        gap = dict(schema_version=1, exit_code=2, available=False, reason="no data")
        for doc in (good, fail, gap):
            emit(doc, doc["exit_code"])
            q = self.run_cli(*COMPARE, "null", "--json")
            self.assertEqual(q.returncode, doc["exit_code"], q.stderr)
            for result in (json.loads(q.stdout), self.call(dict(ARGS, mode="null"))):
                self.assertEqual(result.pop("release_pair")["companion"], str(engine))
                self.assertEqual(result, doc)

        # Doctor may have per-value checks and no overall "passed" member.
        reading = dict(schema_version=1, exit_code=0, available=True, reason="")
        emit(reading, 0)
        doctor = ["audio", "validate", "doctor", "a.wav", "--loudness", "--json"]
        q = self.run_cli(*doctor)
        self.assertEqual(q.returncode, 0, q.stdout)
        self.assertIn("release_pair", json.loads(q.stdout))
        self.assertIn("release_pair", self.call(dict(operation="loudness", file="a.wav")))

        for doc, code in [
            ({"passed": True}, 0), (reading, 0), (dict(good, available=False), 0),
            (dict(fail, available=False), 1), (dict(gap, available=True), 2),
            (dict(good, reason=None), 0), (dict(good, passed=False), 0),
            (dict(good, exit_code=1), 0), (dict(gap, passed=True), 2),
            (dict(gap, reason=""), 2), (dict(good, available=1), 0),
        ]:
            emit(doc, code)
            with self.subTest(via="cli", doc=doc):
                q = self.run_cli(*COMPARE, "null", "--json")
                self.assertEqual(q.returncode, 2, q.stdout)
                self.check_invalid_report(json.loads(q.stdout))
            with self.subTest(via="mcp", doc=doc):
                self.check_invalid_report(self.call(dict(ARGS, mode="null")))

        # Raw WAV summaries have no measurement verdict.
        emit({"frames": 4096}, 0)
        q = self.run_cli("audio", "validate", "summarize", "a.wav", "--json")
        self.assertEqual(q.returncode, 0, q.stderr)
        self.assertEqual(json.loads(q.stdout)["frames"], 4096)
        q = self.run_cli(*doctor)
        self.assertEqual(q.returncode, 2, q.stdout)
        self.check_invalid_report(json.loads(q.stdout))

    def check_invalid_report(self, doc):
        self.assertEqual(doc["exit_code"], 2)
        self.assertIs(doc["available"], False)
        self.assertIn("companion-report-unavailable", doc["reason"])
        self.assertNotIn("passed", doc)

    @unittest.skipUnless(os.name == "posix", "exercises a live stdio server across a file swap")
    def test_restart_server(self):
        request = dict(jsonrpc="2.0", method="tools/call", id=1,
                       params=dict(name="pulp_audio_validate", arguments=dict(ARGS, mode="spectral")))
        with subprocess.Popen([self.mcp], env=self.env, cwd=self.home, text=True,
                              encoding="utf-8",
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as server:
            try:
                def send():
                    server.stdin.write(json.dumps(request) + "\n")
                    server.stdin.flush()
                    self.assertTrue(select.select([server.stdout], [], [], 15)[0])
                    return json.loads(server.stdout.readline())["result"]["structuredContent"]
                first = send()
                self.assertTrue(first.get("passed"), first)
                self.fake()
                for tool in (self.cli, self.mcp):
                    tool.unlink()
                    tool.write_text("#!/bin/sh\necho 0.1.2\n", encoding="utf-8")
                    tool.chmod(0o700)
                # A running server must keep its launch path across an installer swap.
                self.mcp.rename(self.home / "replacement")
                self.mcp.symlink_to(self.home / "replacement")
                request["id"] += 1
                changed = send()
                self.refusal(changed, self.mcp, self.cpp, "version-mismatch")
                self.assertNotIn("upgrade", changed["reason"])
                self.assertFalse(self.marker.exists())
            finally:
                server.stdin.close()
                server.wait(timeout=12)
        for tool in TOOLS:
            (self.bin / tool.name).unlink()
            shutil.copy2(tool, self.bin)
        self.assertTrue(self.call(dict(ARGS, mode="spectral")).get("passed"))

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_latency_exit(self):
        self.env["PULP_RS_CPP_BINARY"] = str(self.cpp)
        self.fake(f'echo "Pulp SDK version: {self.version}"; exit 0')
        self.cpp.write_text(self.cpp.read_text(encoding="utf-8").split('echo "$*"')[0] +
                            'echo disproven >&2\necho proof > "$HOME/latency"\nexit 1\n',
                            encoding="utf-8")
        q = self.run_cli("audio", "render", "--latency-report", "latency", "--json")
        self.assertEqual(q.returncode, 1, q.stderr)
        self.assertEqual(q.stdout, "")
        self.assertIn("disproven", q.stderr)
        self.assertIn("override", q.stderr)
        self.assertEqual((self.home / "latency").read_text(encoding="utf-8"), "proof\n")

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_fast_version(self):
        self.fake('echo probe >> "$HOME/invoked"; echo "Pulp SDK version: 0.1.2"; exit 0')
        for rollback in ("", "1"):
            self.env["PULP_USE_CPP"] = rollback
            for flag in ("--version", "-V"):
                q = self.run_cli(flag)
                self.assertEqual(q.returncode, 0)
                self.assertEqual(q.stdout.strip(), self.version)
                self.assertEqual(q.stderr, "")
        del self.env["PULP_USE_CPP"]
        self.assertFalse(self.marker.exists())
        self.assertIn("version-mismatch", self.run_cli("version").stderr)
        self.assertEqual(self.marker.read_text(encoding="utf-8"), "probe\n")
        self.assertEqual(self.run_cli(*COMPARE, "null", "--json").returncode, 2)
        self.assertEqual(self.marker.read_text(encoding="utf-8"), "probe\nprobe\n")

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_source_advice(self):
        self.checkout()
        build = self.home / "build"
        build.mkdir()
        (build / "CMakeCache.txt").touch()
        launcher = build / self.cli.name
        shutil.copy2(self.cli, launcher)
        for args in [("version",), ("doctor", "--versions", "--json"), (*COMPARE, "null", "--json")]:
            q = self.run_cli(*args, command=launcher)
            self.assertEqual(q.returncode, 2 if args[0] == "audio" else 0, q.stderr)
            self.source_advice(q.stdout + q.stderr)
            if args[0] == "audio":
                self.assertIn("binary-missing", q.stdout)

    def source_advice(self, text):
        self.assertNotIn("upgrade --install", text)
        self.assertIn("--target pulp-cli", text)
        self.assertIn(str(self.home / "build"), text)

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_large_override(self):
        self.env["PULP_RS_CPP_BINARY"] = str(self.cpp)
        size = (4 << 20) + 80
        for release in (self.version, FAKE_VERSION):
            self.fake(f'echo "Pulp SDK version: {release}"; exit 0')
            self.cpp.write_text(self.cpp.read_text(encoding="utf-8").split('echo "$*"')[0] +
                                f"printf '{{\"exit_code\":0,\"data\":\"%0{size}d\"}}' 1\n",
                                encoding="utf-8")
            q = self.run_cli("audio", "render", "--json")
            self.assertEqual(q.returncode, 0, q.stderr)
            report = json.loads(q.stdout)
            self.assertEqual(len(report["data"]), size)
            self.assertIn("release_pair", report)
            self.assertEqual(report["release_pair"]["companion_version"], release)

    @unittest.skipUnless(os.name == "posix", "exercises POSIX interrupt delivery")
    def test_interrupt_override(self):
        self.check_cleanup('echo "$$" > "$HOME/invoked"\nexec /bin/sleep 25', signal.SIGINT)

    @unittest.skipUnless(os.name == "posix", "exercises POSIX interrupt delivery")
    def test_interrupt_probe(self):
        self.check_cleanup('echo "$$" > "$HOME/invoked"\nexec /bin/sleep 25', signal.SIGTERM,
                           probe=True)

    @unittest.skipUnless(os.name == "posix", "exercises POSIX interrupt delivery")
    def test_ignored_interrupt(self):
        # nohup and background shells start programs with the interrupt ignored.
        self.env["PULP_RS_CPP_BINARY"] = str(self.cpp)
        self.fake()
        self.cpp.write_text(self.cpp.read_text(encoding="utf-8").split('echo "$*"')[0] +
                            'echo "$$" > "$HOME/invoked"\n/bin/sleep 1\n'
                            """echo '{"exit_code":0,"passed":true}'\n""",
                            encoding="utf-8")
        previous = signal.signal(signal.SIGINT, signal.SIG_IGN)
        try:
            q = subprocess.Popen([self.cli, "audio", "render", "--json"], env=self.env,
                                 cwd=self.home, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        finally:
            signal.signal(signal.SIGINT, previous)
        with q:
            for _ in range(500):
                if self.marker.exists() or q.poll() is not None:
                    break
                time.sleep(.01)
            self.assertTrue(self.marker.exists(), "delegate never started")
            q.send_signal(signal.SIGINT)
            data, _ = q.communicate(timeout=10)
        self.assertEqual(q.returncode, 0)
        self.assertTrue(json.loads(data)["passed"])

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_list_starts_nothing(self):
        listing = ["audio", "validate", "list", "--json"]
        native = json.loads(self.run_cli(*listing, command=self.cpp).stdout)
        self.assertEqual(json.loads(self.run_cli("--no-color", *listing, command=self.cpp).stdout), native)
        q = self.run_cli(*listing)
        self.assertEqual(q.returncode, 0, q.stderr)
        self.assertEqual(json.loads(q.stdout), native)
        self.assertEqual(self.call(dict(operation="list")), native)
        self.assertIs(native["available"], True)
        self.assertIs(native["release_checked"], False)
        self.assertEqual(self.run_cli(*listing, "--other").returncode, 1)
        text = [self.run_cli(*listing[:-1], command=c).stdout.split() for c in (None, self.cpp)]
        self.assertEqual(*text)
        # Any start of this engine leaves a marker, also a version check.
        self.trap(self.cpp, self.version)
        self.run_cli("version", command=self.cpp)
        self.assertTrue(self.marker.exists(), "the trap does not work")
        self.marker.unlink()
        for rollback in ("", "1"):
            self.env["PULP_USE_CPP"] = rollback
            for prefix in ([], ["--no-color"]):
                q = self.run_cli(*prefix, *listing)
                self.assertEqual(q.returncode, 0, q.stderr)
                self.assertEqual(json.loads(q.stdout), native)
                help_out = self.run_cli(*prefix, *listing[:-1], "--help")
                self.assertIn("list [--json]", help_out.stdout)
        del self.env["PULP_USE_CPP"]
        self.assertEqual(self.call(dict(operation="list")), native)
        self.assertFalse(self.marker.exists(), "listing started the engine")

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_empty_tool_home(self):
        # An empty PULP_HOME means the default folder in all three programs.
        wrapper = self.home / ".pulp/tools/python-envs/audio-quality-lab/run.sh"
        wrapper.parent.mkdir(parents=True)
        self.trap(wrapper, "0")
        listing = ["audio", "validate", "list", "--json"]
        self.env.update(PULP_HOME="", PATH="")
        # The owner cannot run a file with mode 0601.
        for mode, present in ((0o700, True), (0o601, False)):
            wrapper.chmod(mode)
            native = json.loads(self.run_cli(*listing, command=self.cpp).stdout)
            self.assertIs(native["delegate"]["installed"], present)
            self.assertEqual(json.loads(self.run_cli(*listing).stdout), native)
            self.assertEqual(self.call(dict(operation="list")), native)
        self.assertFalse(self.marker.exists())

    def trap(self, path, version):
        path.unlink(missing_ok=True)
        path.write_text(f'#!/bin/sh\necho "$*" >> "$HOME/invoked"\n'
                        f'echo "Pulp SDK version: {version}"\n', encoding="utf-8")
        path.chmod(0o700)

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_path_is_not_an_engine(self):
        # The decoy has the right version, so only its place can rule it out.
        self.cpp.unlink()
        self.trap(self.home / self.cpp.name, self.version)
        q = self.run_cli("audio", "validate", "list", "--json")
        self.assertEqual(q.returncode, 0, q.stderr)
        listed = json.loads(q.stdout)
        self.assertEqual(listed, self.call(dict(operation="list")))
        self.assertIs(listed["available"], False)
        for row in listed["operations"]:
            self.assertIs(row["available"], False)
            self.assertIn("pulp-cpp", row["reason"])
            self.assertIn("matching pulp-cpp beside pulp and pulp-mcp", row["next_step"])
        q = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(q.returncode, 2, q.stderr)
        refusal = json.loads(q.stdout)
        self.refusal(refusal, self.cli, self.cpp, "binary-missing")
        self.assertIn("PULP_RS_CPP_BINARY", refusal["reason"])
        self.refusal(self.call(dict(ARGS, mode="null")), self.mcp, self.cpp, "binary-missing")
        self.assertFalse(self.marker.exists(), "the program on PATH was started")

    @unittest.skipUnless(os.name == "posix", "uses symbolic links")
    def test_symlinked_launcher_uses_real_installation(self):
        link = self.home / self.cli.name
        link.symlink_to(self.cli)
        self.trap(self.home / self.cpp.name, self.version)
        args = ("audio", "validate", "list", "--json")
        q = self.run_cli(*args, command=link)
        self.assertEqual(q.returncode, 0, q.stderr)
        self.assertTrue(json.loads(q.stdout)["available"])
        q = self.run_cli(*COMPARE, "null", "--tolerance", "-60", "--json", command=link)
        self.assertEqual(q.returncode, 1, q.stderr)
        self.assertIs(json.loads(q.stdout)["passed"], False)
        self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_named_build(self):
        # The installed pair and the default build both look usable.
        (self.home / "build/tools/cli").mkdir(parents=True)
        self.trap(self.home / "build/tools/cli" / self.cpp.name, self.version)
        named = self.home / "named"
        for project in (False, True):
            if project:
                self.checkout()
            for value in ("missing", str(named)):
                with self.subTest(project=project, value=value):
                    self.env["PULP_BUILD_DIR"] = value
                    listing = self.call(dict(operation="list"))
                    self.assertIs(listing["available"], False)
                    for row in listing["operations"]:
                        self.assertIn("rebuild the MCP build selected by PULP_BUILD_DIR", row["next_step"])
                    doc = self.call(dict(ARGS, mode="spectral"))
                    self.assertEqual(doc["exit_code"], 2)
                    self.assertIn("binary-missing", doc["reason"])
                    self.assertIn(str(self.home / value), doc["reason"])
        self.assertFalse(self.marker.exists())
        engine = named / "tools/cli/Release" / self.cpp.name
        engine.parent.mkdir(parents=True)
        shutil.copy2(self.cpp, engine)
        # A file that cannot run does not hide the engine of this build.
        blocked = named / "tools/cli" / self.cpp.name
        blocked.touch()
        for mode in (0o600, 0o601, 0o610):
            blocked.chmod(mode)
            doc = self.call(dict(ARGS, mode="spectral"))
            self.assertTrue(doc.get("passed"), doc)
            self.assertEqual(doc["release_pair"]["companion"], str(engine))
        self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses inherited file descriptors")
    def test_inherited_output(self):
        # A complete-looking response is unsafe while a writer is still alive.
        for sig in (None, signal.SIGINT):
            self.check_cleanup('/bin/sleep 25 &\necho "$!" > "$HOME/invoked"\n'
                               """echo '{"exit_code":0,"passed":true}'""", sig)

    def check_cleanup(self, script, sig, probe=False):
        self.env["PULP_RS_CPP_BINARY"] = str(self.cpp)
        self.fake(script if probe else None)
        if not probe:
            self.cpp.write_text(self.cpp.read_text(encoding="utf-8").split('echo "$*"')[0] + script + "\n", encoding="utf-8")

        def alive(pid):
            return process_liveness.pid_alive(pid)

        for terminal in ((False, True) if sig else (False,)):
            with self.subTest(sig=sig, terminal=terminal):
                self.marker.unlink(missing_ok=True)
                child = None
                with subprocess.Popen([self.cli, "audio", "render", "--json"], env=self.env,
                                      cwd=self.home, start_new_session=True, stdout=subprocess.PIPE,
                                      stderr=subprocess.DEVNULL) as q:
                    try:
                        for _ in range(500):
                            if self.marker.exists() and self.marker.read_text(encoding="utf-8").strip():
                                break
                            if q.poll() is not None:
                                break
                            time.sleep(.01)
                        self.assertTrue(self.marker.exists(), "delegate never started")
                        child = int(self.marker.read_text(encoding="utf-8"))
                        self.assertIs(alive(child), True)
                        if sig:
                            if terminal:
                                os.killpg(q.pid, sig)
                            else:
                                q.send_signal(sig)
                        try:
                            data, _ = q.communicate(timeout=4)
                        except subprocess.TimeoutExpired:
                            self.fail("launcher blocked on an inherited pipe")
                        if sig:
                            self.assertIn(q.returncode, (-sig, 128 + sig))
                            self.assertFalse(data)
                        else:
                            self.assertEqual(q.returncode, 2)
                            self.assertIs(json.loads(data)["available"], False)
                        for _ in range(100):
                            if alive(child) is False:
                                break
                            time.sleep(.01)
                        self.assertIs(alive(child), False,
                                      "audio process left after launcher exit")
                    finally:
                        if q.poll() is None:
                            q.kill()
                        if child and alive(child) is True:
                            os.kill(child, signal.SIGKILL)

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_checkout(self):
        built = self.checkout_engine()
        launcher = built.parents[2] / self.cli.name
        shutil.copy2(self.cli, launcher)
        shutil.copy2(self.cpp, built)
        args = [*COMPARE, "spectral", "--tolerance", "-60", "--json"]
        direct = self.run_cli(*args, command=built)
        self.assertEqual(direct.returncode, 0, direct.stderr)
        self.assertNotIn("release_pair", json.loads(direct.stdout))
        with self.subTest(selection="automatic"):
            auto = self.run_cli(*args, command=launcher)
            self.assertEqual(auto.returncode, 0, auto.stderr)
            self.assertEqual(auto.stdout, direct.stdout)
        with self.subTest(selection="override"):
            self.env["PULP_RS_CPP_BINARY"] = str(built)
            override = self.run_cli(*args, command=launcher)
            del self.env["PULP_RS_CPP_BINARY"]
            self.assertEqual(override.returncode, 0, override.stderr)
            pair = json.loads(override.stdout)["release_pair"]
            self.assertEqual(pair["selection"], "override")
            self.assertEqual(pair["companion"], str(built))
        with self.subTest(selection="same-build MCP"):
            installed = self.mcp
            self.mcp = built.parents[1] / "mcp" / installed.name
            self.mcp.parent.mkdir()
            shutil.copy2(installed, self.mcp)
            self.assertEqual(self.call(dict(ARGS, mode="spectral")), json.loads(direct.stdout))
            self.mcp = installed
        self.fake()
        self.cpp.replace(built)
        q = self.run_cli(*COMPARE, "null", "--json", command=launcher)
        self.assertEqual(q.returncode, 0)
        self.source_advice(self.run_cli("version", command=launcher).stderr)
        doc = self.call(dict(ARGS, mode="null"))
        self.assertTrue(doc.get("passed"))
        for part in (self.version, FAKE_VERSION, str(built)):
            self.assertIn(part, json.dumps(doc))
            self.assertIn(part, q.stdout)
        self.assertTrue(self.marker.is_file())
        built.write_text(built.read_text(encoding="utf-8").replace(FAKE_VERSION, self.version), encoding="utf-8")
        equal = self.call(dict(ARGS, mode="null"))
        self.assertIn("release_pair", equal)
        self.assertEqual(equal["release_pair"]["companion"], str(built))
        built.write_text(
            built.read_text(encoding="utf-8").replace(
                '{"schema_version"', '{"release_pair":{},"schema_version"'),
            encoding="utf-8")
        duplicate = self.call(dict(ARGS, mode="null"))
        self.assertEqual(duplicate["exit_code"], 2)
        self.assertNotIn("passed", duplicate)
        built.unlink()
        doc = self.call(dict(ARGS, mode="null"))
        self.assertEqual(doc["exit_code"], 2)
        self.source_advice(doc["reason"])

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_unknown(self):
        for probe in ["echo 'pulp v0.1.2'; exit 0", "printf '%05000d' 1; exit 0",
                      f"echo 'Update available'; echo 'Pulp SDK version: {self.version}'; exit 0",
                      f"echo 'Pulp SDK version: {self.version}'; exit 3",
                      "echo 'Pulp SDK version: 1.331.0-rc.1'; exit 0",
                      "echo 'Pulp SDK version: 1.001.0'; exit 0"]:
            self.fake(probe)
            q = self.run_cli(*COMPARE, "null", "--json")
            self.assertEqual(q.returncode, 2, q.stdout)
            self.refusal(json.loads(q.stdout), self.cli, self.cpp, "version-unknown")
            self.refusal(self.call(dict(ARGS, mode="null")), self.mcp, self.cpp, "version-unknown")
            self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_timeout(self):
        self.fake("exec /bin/sleep 45")
        q = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(q.returncode, 2)
        self.assertIn("probe-timeout", q.stdout)
        for report in (json.loads(q.stdout), self.call(dict(ARGS, mode="null"))):
            self.assertEqual(report["exit_code"], 2)
            self.assertIs(report["available"], False)
            self.assertIn("probe-timeout", report["reason"])
            self.assertIn("retry", report["reason"].lower())
            self.assertNotIn("upgrade", report["reason"])
        self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_first_start(self):
        self.fake(f'/bin/sleep 3.3; echo "Pulp SDK version: {self.version}"; exit 0')
        q = self.run_cli(*COMPARE, "null", "--json")
        self.assertEqual(q.returncode, 0, q.stdout)
        self.assertTrue(self.call(dict(ARGS, mode="null")).get("passed"))
        self.assertTrue(self.marker.exists())
        self.cpp.unlink()
        self.marker.unlink()
        self.fake()
        self.assertEqual(self.run_cli(*COMPARE, "null", "--json").returncode, 2)
        self.assertFalse(self.marker.exists())

    @unittest.skipUnless(os.name == "posix", "uses an executable shell fixture")
    def test_server_source_advice(self):
        self.checkout()
        missing = self.call(dict(ARGS, mode="spectral"))
        self.assertEqual(missing["exit_code"], 2)
        self.source_advice(missing["reason"])
        # A project that only uses Pulp keeps the installed pair.
        (self.home / "tools/cli/pulp_cli.cpp").unlink()
        self.assertTrue(self.call(dict(ARGS, mode="spectral")).get("passed"))
        self.cpp.unlink()
        self.assertNotIn("Rebuild", self.call(dict(ARGS, mode="spectral"))["reason"])
        self.cli.unlink()
        orphaned = self.call(dict(ARGS, mode="spectral"))
        self.assertEqual(orphaned["exit_code"], 2)
        self.assertIn("Restore the complete CLI package", orphaned["reason"])
        self.assertNotIn("upgrade", orphaned["reason"])


if __name__ == "__main__":
    TOOLS = tuple(Path(arg).resolve(strict=True) for arg in sys.argv[1:4])
    del sys.argv[1:4]
    unittest.main()
