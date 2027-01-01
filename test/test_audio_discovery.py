"""Check installed audio discovery with no project, broker or system tools."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / "build/tools/cli/pulp-cpp"
MCP = ROOT / "build/tools/mcp/pulp-mcp"


class Discovery(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.bin = self.root / "sdk" / "bin"
        self.bin.mkdir(parents=True)
        self.cli = self.bin / "pulp-cpp"
        self.server = self.bin / "pulp-mcp"
        shutil.copy2(CLI, self.cli)
        shutil.copy2(MCP, self.server)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("PULP_")}
        self.env.update(PATH="", HOME=str(self.root), PULP_HOME=str(self.root),
                        TMPDIR=str(self.root), PULP_DEBUG="1", PULP_UPDATE_CHECK_DISABLED="1",
                        PULP_SCAN_WORKER=str(self.bin / "pulp-scan-worker"))
        self.wrapper = self.root / "tools/python-envs/audio-quality-lab/run.sh"
        for name in ("pulp-control-broker", "pulp-scan-worker", "pulp-clap-worker", "pulp"):
            self.trap(self.bin / name)

    def trap(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#!/bin/sh\necho "$0" >> "$HOME/started"\nexit 99\n', encoding="utf-8")
        path.chmod(0o755)

    def snapshot(self):
        return {p.relative_to(self.root): (p.stat().st_size, p.stat().st_mtime_ns)
                for p in self.root.rglob("*")}

    def invoke(self, *args, request=None):
        before = self.snapshot()
        result = subprocess.run(args, cwd=self.root, env=self.env, capture_output=True,
                                encoding="utf-8", timeout=15, input=request)
        self.assertEqual(before, self.snapshot(), "discovery changed the working directory")
        self.assertNotIn("update-banner", result.stderr)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def rpc(self, **args):
        request = {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}
        if args:
            request.update(method="tools/call",
                           params={"name": "pulp_audio_validate", "arguments": args})
        result = self.invoke(self.server, request=json.dumps(request) + "\n")["result"]
        return result["structuredContent"] if args else result["tools"]

    def listing(self):
        return self.invoke(self.cli, "audio", "validate", "list", "--json")

    def test_routes_match_catalog(self):
        rows = self.listing()["operations"]
        ids = {row["id"] for row in rows}
        self.assertEqual(len(rows), len(ids))
        cli = (ROOT / "tools/cli/cmd_audio_validate.cpp").read_text(encoding="utf-8")
        dispatch = cli.split("int cmd_audio_validate(")[1]
        verbs = set(re.findall(r'if\s*\(verb\s*==\s*"([^"]+)"\s*\)', dispatch))
        doctor = cli.split("int run_doctor(")[1].split("if (file.empty())")[0]
        # All selector flags in the dispatch and legacy parser, excluding value options.
        flags = set(re.findall(r'"--([a-z-]+)"', doctor))
        options = {"channel", "fundamental", "reported-samples", "latency-",
                   "integrated-lufs-min", "integrated-lufs-max", "lra-max", "true-peak-max"}
        self.assertEqual(ids, (verbs - {"list", "doctor"}) |
                         {"doctor." + flag for flag in flags - options})
        handler = (ROOT / "tools/mcp/mcp_audio_tools.cpp").read_text(encoding="utf-8")
        routes = set(re.findall(r'operation\s*==\s*"([^"]+)"', handler.split("handle_audio_validate(")[1]))
        advertised = {r["mcp_operation"] for r in rows if r["mcp"]}
        self.assertEqual(advertised, routes)
        tools = [t for t in self.rpc() if t["name"] == "pulp_audio_validate"]
        self.assertEqual(len(tools), 1)
        enum = tools[0]["inputSchema"]["properties"]["operation"]["enum"]
        self.assertCountEqual(enum, routes | {"list"})
        for row in rows:
            if row["mcp"]:
                self.assertEqual(row["mcp_operation"], row["id"].split(".")[-1])

    def test_passive_pair(self):
        self.trap(self.wrapper)
        expected = self.listing()
        self.assertTrue(expected["delegate"]["installed"])
        self.assertTrue(all(row["available"] for row in expected["operations"]))
        self.assertIs(expected["release_checked"], False)
        self.assertEqual(self.rpc(operation="list"), expected)
        for trap in (self.wrapper, self.bin / "pulp-scan-worker", self.bin / "pulp-control-broker"):
            control = subprocess.run([trap], env=self.env, cwd=self.root, timeout=5)
            self.assertEqual(control.returncode, 99)
            marker = self.root / "started"
            self.assertEqual(marker.read_text(encoding="utf-8").strip(), str(trap))
            marker.unlink()
        # Even a CLI probe would leave a marker here.
        self.cli.unlink()
        self.trap(self.cli)
        self.assertEqual(self.rpc(operation="list"), expected)

    def test_advisory_project_requirement(self):
        request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                   "params": {"name": "pulp_audio_compare", "arguments": {}}}
        result = self.invoke(self.server, request=json.dumps(request) + "\n")
        self.assertIn("pulp audio compare --help", result["result"]["content"][0]["text"])

    def test_delegate_lookup(self):
        missing = self.listing()["delegate"]
        self.assertFalse(missing["installed"])
        self.assertTrue(missing["reason"])
        self.assertIn("pulp tool install audio-quality-lab", missing["next_step"])
        managed = self.root / "tools/audio-quality-lab/bin/audio-quality-lab"
        self.trap(managed)
        self.assertTrue(self.listing()["delegate"]["installed"])
        managed.unlink()
        self.trap(self.bin / "audio-quality-lab")
        self.env["PATH"] = str(self.bin)
        self.assertTrue(self.listing()["delegate"]["installed"])
        self.assertTrue(self.rpc(operation="list")["delegate"]["installed"])

    def test_non_executable_managed_delegate_does_not_shadow_wrapper(self):
        managed = self.root / "tools/audio-quality-lab/bin/audio-quality-lab"
        managed.parent.mkdir(parents=True, exist_ok=True)
        managed.write_text("managed\n", encoding="utf-8")
        managed.chmod(0o600)
        self.trap(self.wrapper)
        listing = self.listing()
        self.assertTrue(listing["delegate"]["installed"])
        self.assertEqual(listing, self.rpc(operation="list"))
        result = self.compare()
        self.assertEqual(result.returncode, 99, result.stderr)
        self.assertEqual((self.root / "started").read_text(encoding="utf-8").strip(),
                         str(self.wrapper))

    def test_non_executable_wrapper_is_missing(self):
        self.trap(self.wrapper)
        self.wrapper.chmod(0o600)
        result = self.compare()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("Audio Quality Lab is not installed", result.stderr)
        self.assertFalse((self.root / "started").exists())

    def compare(self):
        return subprocess.run([self.cli, "audio", "compare", "reference.wav", "candidate.wav"],
                              cwd=self.root, env=self.env, capture_output=True, encoding="utf-8", timeout=15)

    def check_unavailable(self):
        report = self.rpc(operation="list")
        self.assertEqual(report["exit_code"], 0)
        self.assertFalse(report["available"])
        self.assertTrue(report["operations"])
        for row in report["operations"]:
            self.assertFalse(row["available"])
            self.assertIn("pulp-cpp", row["reason"])
            self.assertIn("install", row["next_step"])
        refusal = self.rpc(operation="loudness", file="capture.wav")
        self.assertEqual(refusal.get("exit_code"), 2)
        self.assertIn("binary-missing", refusal["reason"])
        self.assertFalse((self.root / "started").exists(), "a wrong program was started")

    def test_missing_engine(self):
        # An executable launcher and an engine on PATH stay beside the missing one.
        decoy = self.root / "other" / "pulp-cpp"
        self.trap(decoy)
        self.env["PATH"] = str(decoy.parent)
        self.assertTrue(self.rpc(operation="list")["available"])
        self.cli.unlink()
        for state in ("missing", "non-executable"):
            with self.subTest(state=state):
                if state == "non-executable":
                    self.cli.touch(mode=0o600)
                self.check_unavailable()

    def test_project_selection(self):
        # CMakeLists.txt and core/ also describe a project that only uses Pulp.
        (self.root / "CMakeLists.txt").touch()
        (self.root / "core").mkdir()
        self.assertTrue(self.rpc(operation="list")["available"])
        # A Pulp checkout never borrows the installed engine.
        source = self.root / "tools/cli/pulp_cli.cpp"
        source.parent.mkdir(parents=True, exist_ok=True)
        source.touch()
        self.check_unavailable()
        # Neither does a build folder that the caller names.
        source.unlink()
        self.env["PULP_BUILD_DIR"] = "named"
        self.check_unavailable()
        built = self.root / "named/tools/cli/Release/pulp-cpp"
        self.trap(built)
        self.assertTrue(self.rpc(operation="list")["available"])
        self.assertFalse((self.root / "started").exists())


if __name__ == "__main__":
    if len(sys.argv) == 3:
        CLI, MCP = (Path(arg).resolve() for arg in sys.argv[1:])
    unittest.main(argv=sys.argv[:1], verbosity=2)
