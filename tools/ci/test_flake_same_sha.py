#!/usr/bin/env python3
"""Tests for tools/ci/flake_same_sha.py: the same-SHA rerun evidence.

GitHub reads are stubbed; ctest, cmake and the reuse record are real where a
test says so. What must hold:
- the base's record is read only from the base's own build.yml merge_group
  run, for that commit, with a usable identity and complete link maps, and
  only `full`-suite passes count;
- our identity is hashed from disk by the code that writes the base's
  record, so the same tree gives the same keys and digests, and a changed
  executable, module or build-tree argument gives different ones;
- a tree whose selection runs a test the base did not, or holds an
  executable or module the base did not build, does not match;
- reruns run alone with a private TMPDIR and no runner command files, tokens
  or $RUNNER_TEMP paths, end within their budget, and leave no process behind.

Run:
    python3 tools/ci/test_flake_same_sha.py
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import flake_same_sha as same  # noqa: E402

FLAKY = "Mixer meter settles under load"
REAL = "Mixer gain law is unity at 0 dB"
SHA_A = "a" * 64
SHA_B = "b" * 64


def write(path: Path, text: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


class RerunAndIdentityTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.build = Path(self.tmp.name) / "build"
        self.work = Path(self.tmp.name) / "work"
        self.work.mkdir(parents=True)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_reruns_get_a_private_tmpdir_and_no_runner_files(self) -> None:
        env = {"PATH": "/usr/bin", "RUNNER_TEMP": "/r/tmp", "TMPDIR": "/r/tmp",
               "PULP_A2T_HEADROOM_OUT": "/elsewhere/h.json", "PULP_GATE_NOTES": "/r/tmp/notes",
               "GITHUB_OUTPUT": "/runner/out", "GITHUB_ENV": "/runner/env", "GITHUB_STEP_SUMMARY": "/runner/s",
               "GH_TOKEN": "t", "PULP_BUILD_DIR": "build-macos",
               "ACTIONS_RUNTIME_TOKEN": "r", "ACTIONS_ID_TOKEN_REQUEST_URL": "https://x", "NPM_TOKEN": "n",
               "PULP_NOTARY_PASSWORD": "p", "MY_API_KEY": "k", "AWS_SECRET_ACCESS_KEY": "s",
               "PULP_RESOLVED": "/elsewhere/x"}
        out = same.rerun_env(env, self.work)
        self.assertEqual(out["PATH"], "/usr/bin", "control: ordinary variables are kept")
        self.assertEqual(out["PULP_BUILD_DIR"], "build-macos")
        self.assertIn("PULP_RESOLVED", out, "control: a path outside RUNNER_TEMP is kept")
        real = self.work / "real-temp"
        real.mkdir()
        link = self.work / "linked-temp"
        link.symlink_to(real)
        resolved = os.path.realpath(real) + "/out.json"
        self.assertNotIn(str(link), resolved, "control: the two spellings differ")
        self.assertNotIn("PULP_RESOLVED", same.rerun_env(dict(env, RUNNER_TEMP=str(link), PULP_RESOLVED=resolved),
                                                         self.work),
                         "the resolved spelling of RUNNER_TEMP counts too")
        for gone in ("PULP_A2T_HEADROOM_OUT", "PULP_GATE_NOTES", "GITHUB_OUTPUT", "GITHUB_ENV",
                     "GITHUB_STEP_SUMMARY", "GH_TOKEN", "RUNNER_TEMP", "ACTIONS_RUNTIME_TOKEN",
                     "ACTIONS_ID_TOKEN_REQUEST_URL", "NPM_TOKEN", "PULP_NOTARY_PASSWORD", "MY_API_KEY",
                     "AWS_SECRET_ACCESS_KEY"):
            self.assertNotIn(gone, out)
        private = str(self.work / "same-sha-tmp")
        self.assertEqual((out["TMPDIR"], out["TMP"], out["TEMP"]), (private, private, private))
        self.assertTrue(Path(private).is_dir())

    def test_run_reruns_passes_the_scrubbed_environment(self) -> None:
        seen = {}
        real = same._bounded
        same._bounded = lambda cmd, budget, poll=0.25, env=None: seen.update(env=env) or None
        old = os.environ.get("PULP_A2T_HEADROOM_OUT")
        os.environ["PULP_A2T_HEADROOM_OUT"] = "/x/h.json"
        try:
            self.assertIsNone(same.run_reruns([FLAKY], self.build, self.work, 10))
        finally:
            same._bounded = real
            if old is None:
                os.environ.pop("PULP_A2T_HEADROOM_OUT", None)
            else:
                os.environ["PULP_A2T_HEADROOM_OUT"] = old
        self.assertIsNotNone(seen.get("env"))
        self.assertNotIn("PULP_A2T_HEADROOM_OUT", seen["env"])
        self.assertEqual(seen["env"]["TMPDIR"], str(self.work / "same-sha-tmp"))

    def test_setsid_children_of_a_bounded_run_are_killed(self) -> None:
        if sys.platform != "darwin":
            self.skipTest("ps -E is the macOS form")
        pidfile = Path(self.tmp.name) / "child.pid"
        spawn = ("import subprocess, time; "
                 "p = subprocess.Popen(['sleep', '60'], start_new_session=True); "
                 f"open({str(pidfile)!r}, 'w').write(str(p.pid)); time.sleep(1)")
        self.assertEqual(same._bounded([sys.executable, "-c", spawn], budget=20), 0)
        child = int(pidfile.read_text(encoding="utf-8"))
        time.sleep(0.3)
        alive = subprocess.run(["ps", "-p", str(child), "-o", "stat="], capture_output=True, text=True, encoding="utf-8").stdout
        self.assertEqual(alive.strip(), "", f"setsid child {child} survived ({alive.strip()})")

    def test_the_budget_kills_a_hung_rerun(self) -> None:
        import shutil
        if not shutil.which("sleep") or sys.platform == "win32":
            self.skipTest("needs sleep")
        real = same.subprocess.Popen
        same.subprocess.Popen = lambda cmd, **kw: real(["sleep", "30"] if cmd[0] == "ctest" else cmd, **kw)
        try:
            started = time.monotonic()
            out = same.run_reruns([FLAKY], self.build, self.work, budget=0.5)
        finally:
            same.subprocess.Popen = real
        self.assertIsNone(out)
        self.assertLess(time.monotonic() - started, 10)

    def test_our_identity_is_hashed_from_disk(self) -> None:
        exe = write(self.build / "test/t.sh", "#!/bin/sh\nexit 0\n")
        exe.chmod(0o755)
        plug = write(self.build / "plug.bin", "v1")
        test = {"name": FLAKY, "command": [str(exe), f"--plugin={plug}"]}
        first = same.our_identity(self.build, Path(self.tmp.name), test)
        self.assertEqual(first["key"], "<build>/test/t.sh", first)
        self.assertTrue(first["closure_digest"])
        self.assertEqual(list(first["args"]), ["<build>/plug.bin"])
        plug.write_text("v2", encoding="utf-8")
        self.assertNotEqual(same.our_identity(self.build, Path(self.tmp.name), test)["args"], first["args"])
        outside = same.our_identity(self.build, Path(self.tmp.name),
                                    {"name": FLAKY, "command": ["/bin/sh", "-c", "true"]})
        self.assertIn("not a build-tree file", outside["error"])
        write(self.build / "test/data/in.wav", "w")
        rel = {"name": FLAKY, "command": [str(exe), "data/in.wav"],
               "properties": [{"name": "WORKING_DIRECTORY", "value": str(self.build / "test")}]}
        self.assertEqual(list(same.our_identity(self.build, Path(self.tmp.name), rel)["args"]),
                         ["<build>/test/data/in.wav"])
        write(Path(self.tmp.name) / "fixtures/golden.json", "{}")
        env = {"name": FLAKY, "command": [str(exe)], "properties": [
            {"name": "ENVIRONMENT", "value": [f"GOLDEN={Path(self.tmp.name) / 'fixtures/golden.json'}"]},
            {"name": "REQUIRED_FILES", "value": [str(plug)]}]}
        got = same.our_identity(self.build, Path(self.tmp.name), env)
        self.assertEqual(got["source_refs"], ["fixtures/golden.json"])
        self.assertIn("<build>/plug.bin", got["args"])
        bundle = {"name": FLAKY, "command": [str(exe), str(self.build / "test")]}
        self.assertIsNone(same.our_identity(self.build, Path(self.tmp.name), bundle)["args"]["<build>/test"],
                          "a directory cannot be shown equal to the base's")


class TreeMatchTests(unittest.TestCase):
    KEY = "<build>/test/pulp-test-mixer"

    def base(self, extra=None, ran=(FLAKY,)):
        return same.BaseRecord("900", "base1", dict({self.KEY: {"sha256": SHA_A, "closure_digest": "c" * 64}},
                                                    **(extra or {})), {FLAKY: self.KEY}, "", frozenset(ran))

    def ours(self, extra=None):
        return {"executables": dict({self.KEY: {"sha256": SHA_A, "closure_digest": "c" * 64}},
                                     **(extra or {})), "by_test": {FLAKY: self.KEY}}

    def test_the_same_tree_matches(self) -> None:
        self.assertEqual(same.tree_match(self.ours(), self.base(), {FLAKY}), "")

    def test_a_tree_the_base_did_not_build_or_run_does_not_match(self) -> None:
        self.assertIn("the base did not", same.tree_match(self.ours(), self.base(), {FLAKY, "brand new"}))
        new = {"<build>/test/new": {"sha256": SHA_A, "closure_digest": "c"}}
        self.assertIn("not in the base's build", same.tree_match(self.ours(new), self.base(), {FLAKY}))
        self.assertIn("differs", same.tree_match(self.ours({self.KEY: {"sha256": SHA_B, "closure_digest": "c1"}}),
                                                 self.base(), {FLAKY}))
        self.assertIn("closure", same.tree_match(self.ours({self.KEY: {"sha256": SHA_A, "closure_digest": "d" * 64}}),
                                                 self.base(), {FLAKY}))

    def test_tree_identity_errors_and_missing_mappings_are_unreadable(self) -> None:
        self.assertIn("unreadable", same.tree_match({"executables": {}, "error": "hash failed"},
                                                     self.base(), {FLAKY}))
        self.assertIn("missing executable", same.tree_match({"executables": {}}, self.base(), {FLAKY}))
        self.assertIn("could not be hashed", same.tree_match({"executables": {self.KEY: {"sha256": None}},
                                                               "by_test": {FLAKY: self.KEY}},
                                                              self.base(), {FLAKY}))

    def test_non_build_executable_cannot_skip_base_comparison(self) -> None:
        external = {"/usr/bin/test": {"sha256": SHA_A, "closure_digest": "c" * 64}}
        self.assertIn("non-build", same.tree_match(self.ours(external), self.base(), {FLAKY}))

    def test_a_module_the_base_linked_must_be_compared(self) -> None:
        mod = {"<build>/lib/libplug.dylib": {"sha256": SHA_A, "closure_digest": "b" * 64, "kind": "module"}}
        self.assertIn("could not be compared", same.tree_match(self.ours(), self.base(mod), {FLAKY}))
        self.assertEqual(same.tree_match(self.ours(mod), self.base(mod), {FLAKY}), "", "control: compared")


class RealCtestRerunTests(unittest.TestCase):
    """run_reruns against real ctest: a test that flips passes, one that always fails does not."""

    def test_real_ctest_until_pass(self) -> None:
        import shutil
        import subprocess
        cmake, ctest = shutil.which("cmake"), shutil.which("ctest")
        if not cmake or not ctest or sys.platform == "win32":
            self.skipTest("needs cmake and ctest")
        with tempfile.TemporaryDirectory() as d:
            src, build, work = Path(d) / "src", Path(d) / "build", Path(d) / "work"
            work.mkdir()
            counter = Path(d) / "count"
            write(src / "flip.sh", f'n=$(cat "{counter}" 2>/dev/null || echo 0); n=$((n+1)); '
                                   f'echo $n > "{counter}"; [ $n -ge 3 ]\n')
            write(src / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(f NONE)\n"
                  "enable_testing()\n"
                  f'add_test(NAME "{FLAKY}" COMMAND sh "${{CMAKE_SOURCE_DIR}}/flip.sh")\n'
                  f'add_test(NAME "{REAL}" COMMAND sh -c "exit 1")\n')
            subprocess.run([cmake, "-S", str(src), "-B", str(build)], check=True, capture_output=True)
            out = same.run_reruns([FLAKY, REAL], build, work, budget=120)
            runs = counter.read_text(encoding="utf-8").strip()
        self.assertEqual(out, {FLAKY: "pass", REAL: "fail"})
        self.assertEqual(runs, "3", "the flipping test passes on its third attempt, within the limit")

    def test_identity_parity_with_the_reuse_record(self) -> None:
        # The base's identity comes from `reuse_record.py write`; ours must use
        # the same keys and digests, or every comparison is meaningless.
        import shutil
        import subprocess
        cmake = shutil.which("cmake")
        if not cmake or not shutil.which("ctest") or sys.platform == "win32":
            self.skipTest("needs cmake and ctest")
        with tempfile.TemporaryDirectory() as d:
            src, build, out = Path(d) / "src", Path(d) / "build", Path(d) / "out"
            write(src / "t.sh", "#!/bin/sh\nexit 0\n")
            write(src / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(f NONE)\nenable_testing()\n"
                  'file(COPY "${CMAKE_SOURCE_DIR}/t.sh" DESTINATION "${CMAKE_BINARY_DIR}/bin" '
                  "FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)\n"
                  f'add_test(NAME "{FLAKY}" COMMAND "${{CMAKE_BINARY_DIR}}/bin/t.sh")\n')
            subprocess.run([cmake, "-S", str(src), "-B", str(build)], check=True, capture_output=True)
            listing = subprocess.run(["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True,
                                     capture_output=True, text=True, encoding="utf-8").stdout
            sel = write(Path(d) / "selected.json", listing)
            subprocess.run([sys.executable, str(HERE / "reuse_record.py"), "write", "--out-dir", str(out),
                            "--build-dir", str(build), "--source-root", str(src), "--selected-json", str(sel),
                            "--build-outcome", "success"], check=True, capture_output=True)
            theirs = json.loads((out / "identity.json").read_text(encoding="utf-8"))["executables"]
            ours = same.tree_identity(build, src, json.loads(listing), [])
        self.assertEqual(list(theirs), ["<build>/bin/t.sh"], "control: the record hashed the test binary")
        self.assertEqual(ours["executables"], theirs)

    def test_end_to_end_a_real_reuse_record_through_read_base_record(self) -> None:
        import io
        import shutil
        import zipfile
        cmake = shutil.which("cmake")
        if not cmake or not shutil.which("ctest") or sys.platform == "win32":
            self.skipTest("needs cmake and ctest")
        import reuse_record as rr
        with tempfile.TemporaryDirectory() as d:
            src, build, out = Path(d) / "src", Path(d) / "build", Path(d) / "out"
            write(src / "t.sh", "#!/bin/sh\nexit 0\n")
            write(src / "CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(f NONE)\nenable_testing()\n"
                  'file(COPY "${CMAKE_SOURCE_DIR}/t.sh" DESTINATION "${CMAKE_BINARY_DIR}/bin" '
                  "FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)\n"
                  f'add_test(NAME "{FLAKY}" COMMAND "${{CMAKE_BINARY_DIR}}/bin/t.sh")\n')
            subprocess.run([cmake, "-S", str(src), "-B", str(build)], check=True, capture_output=True)
            junit_path = build / "ctest.junit.xml"
            subprocess.run(["ctest", "--test-dir", str(build), "--output-junit", str(junit_path)],
                           check=True, capture_output=True)
            listing = subprocess.run(["ctest", "--test-dir", str(build), "--show-only=json-v1"], check=True,
                                     capture_output=True, text=True, encoding="utf-8").stdout
            sel = write(Path(d) / "selected.json", listing)
            env = dict(os.environ, GITHUB_RUN_ID="900", GITHUB_SHA="base1", GITHUB_EVENT_NAME="merge_group")
            subprocess.run([sys.executable, str(HERE / "reuse_record.py"), "write", "--out-dir", str(out),
                            "--build-dir", str(build), "--source-root", str(src), "--selected-json", str(sel),
                            "--suite", f"full={junit_path}", "--build-outcome", "success"],
                           check=True, capture_output=True, env=env)
            plug = write(build / "lib/libplug.dylib", "plugin v1")
            key = "<build>/lib/libplug.dylib"

            def served(with_modules: bool):
                job = json.loads((out / "job.json").read_text(encoding="utf-8"))
                ident = json.loads((out / "identity.json").read_text(encoding="utf-8"))
                n = rr.add_modules(ident, [key], build, src) if with_modules else 0
                job["identity"]["modules"] = n
                job["link_members"] = {"modules": n, "usable": True, "unrecorded": 0, "unreadable": 0}
                buf = io.BytesIO()
                with zipfile.ZipFile(buf, "w") as z:
                    z.writestr("job.json", json.dumps(job))
                    z.writestr("identity.json", json.dumps(ident))
                    z.writestr("tests.jsonl", (out / "tests.jsonl").read_text(encoding="utf-8"))

                def gh(path, jq=None):
                    if path.endswith("/runs/900"):
                        return "base1\tmerge_group\t.github/workflows/build.yml\t1"
                    return "77\treuse-record-macos"
                return same.read_base_record("o/r", "900", "base1", gh=gh, gh_bytes=lambda p: buf.getvalue())

            bare = served(False)
            self.assertFalse(bare.read, "control: a real record that hashes no module must refuse")
            self.assertIn("linked module", bare.reason)
            base = served(True)
            self.assertTrue(base.read, base.reason)
            self.assertEqual(base.passed, {FLAKY: "<build>/bin/t.sh"})
            selected = json.loads(listing)
            ours = same.tree_identity(build, src, selected, [key])
            self.assertEqual(same.tree_match(ours, base, {FLAKY}), "")
            plug.write_text("plugin v2", encoding="utf-8")
            changed = same.tree_identity(build, src, selected, [key])
            self.assertIn("libplug.dylib differs", same.tree_match(changed, base, {FLAKY}))

    def test_tree_identity_child_process_hashes_the_tree(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            build, work = Path(d) / "build", Path(d) / "work"
            work.mkdir()
            exe = write(build / "test/t.sh", "#!/bin/sh\nexit 0\n")
            exe.chmod(0o755)
            sel = write(Path(d) / "selected.json", json.dumps({"tests": [{"name": FLAKY, "command": [str(exe)]}]}))
            doc = same.run_tree_identity(build, Path(d), sel, [], work, budget=60)
        self.assertNotIn("error", doc)
        self.assertIn("<build>/test/t.sh", doc["executables"])
        self.assertEqual(doc["by_test"][FLAKY], "<build>/test/t.sh")


class BaseRecordTests(unittest.TestCase):
    def members(self, **job):
        j = dict({"run_id": "900", "merge_sha": "base1", "event": "merge_group",
                  "identity": {"usable": True, "modules": 4},
                  "link_members": {"modules": 4, "usable": True, "unrecorded": 0, "unreadable": 0}}, **job)
        rows = [{"test_id": FLAKY, "suite": "full", "outcome": "pass", "executable": "<build>/t"},
                {"test_id": REAL, "suite": "full", "outcome": "fail", "executable": "<build>/t"},
                {"test_id": "fast", "suite": "pr-fast", "outcome": "pass", "executable": "<build>/t"}]
        entries = {"<build>/t": {"sha256": SHA_A, "closure_digest": "c" * 64}}
        entries.update({f"<build>/module-{i}": {"sha256": SHA_A, "closure_digest": "d" * 64, "kind": "module"}
                        for i in range(4)})
        return {"job.json": json.dumps(j).encode(),
                "identity.json": json.dumps({"executables": entries}).encode(),
                "tests.jsonl": "\n".join(json.dumps(r) for r in rows).encode()}

    def test_only_full_suite_passes_count(self) -> None:
        b = same.parse_record("900", "base1", self.members())
        self.assertTrue(b.read, b.reason)
        self.assertEqual(b.passed, {FLAKY: "<build>/t"})

    def test_a_record_for_another_run_commit_or_event_is_unread(self) -> None:
        for kw in ({"run_id": "901"}, {"merge_sha": "other"}, {"event": "pull_request"},
                   {"identity": {"usable": False}},
                   # No link members, or modules left unhashed: a dlopen'd plugin would go unseen.
                   {"link_members": None}, {"link_members": {"modules": 0}, "identity": {"usable": True, "modules": 0}},
                   {"identity": {"usable": True, "modules": 3}},
                   # Incomplete link maps: a module could be missing from both counts.
                   {"link_members": {"modules": 4, "usable": False, "unrecorded": 0, "unreadable": 0}},
                   {"link_members": {"modules": 4, "usable": True, "unrecorded": 1, "unreadable": 0}},
                   {"link_members": {"modules": 4, "usable": True, "unrecorded": 0, "unreadable": 2}},
                   {"link_members": {"modules": 4}}):
            self.assertFalse(same.parse_record("900", "base1", self.members(**kw)).read, kw)
        self.assertFalse(same.parse_record("900", "base1", {}).read)

    def test_the_run_must_be_build_yml_merge_group_for_the_base(self) -> None:
        def gh(path, jq=None):
            return "\t".join(self.run) if path.endswith("/runs/900") else None
        for run in (["other", "merge_group", ".github/workflows/build.yml", "1"],
                    ["base1", "pull_request", ".github/workflows/build.yml", "1"],
                    ["base1", "merge_group", ".github/workflows/other.yml", "1"]):
            self.run = run
            b = same.read_base_record("o/r", "900", "base1", gh=gh, gh_bytes=lambda p: None)
            self.assertIn("is not build.yml", b.reason, run)

    def test_a_malformed_record_is_unread(self) -> None:
        m = self.members()
        m["tests.jsonl"] = b"[1, 2]"
        self.assertFalse(same.parse_record("900", "base1", m).read)
        for row in ({"test_id": ["x"], "suite": "full", "outcome": "pass", "executable": "<build>/t"},
                    {"test_id": FLAKY, "suite": "full", "outcome": "pass", "executable": {"k": 1}}):
            m = self.members()
            m["tests.jsonl"] += b"\n" + json.dumps(row).encode()
            b = same.parse_record("900", "base1", m)
            self.assertFalse(b.read, row)
            self.assertIn("test row", b.reason)
        for row in ({"suite": "full", "outcome": "fail", "executable": "<build>/t"},
                    {"test_id": "", "suite": "full", "outcome": "fail", "executable": "<build>/t"},
                    {"test_id": FLAKY, "suite": "full", "outcome": "wat", "executable": "<build>/t"},
                    {"test_id": FLAKY, "suite": "full", "outcome": "pass", "executable": None}):
            m = self.members()
            m["tests.jsonl"] += b"\n" + json.dumps(row).encode()
            self.assertFalse(same.parse_record("900", "base1", m).read, row)
        m = self.members()
        duplicate = {"test_id": FLAKY, "suite": "full", "outcome": "fail", "executable": "<build>/t"}
        m["tests.jsonl"] += b"\n" + json.dumps(duplicate).encode()
        self.assertFalse(same.parse_record("900", "base1", m).read)
        m = self.members()
        m["identity.json"] = json.dumps({"executables": {"<build>/t": "x"}}).encode()
        self.assertFalse(same.parse_record("900", "base1", m).read)

    def test_identity_digests_and_module_count_must_be_complete(self) -> None:
        for mutate in (
            lambda entries: entries["<build>/t"].update(sha256="bad"),
            lambda entries: entries["<build>/t"].update(closure_digest="bad"),
            lambda entries: entries.pop("<build>/module-0"),
        ):
            m = self.members()
            identity = json.loads(m["identity.json"])
            mutate(identity["executables"])
            m["identity.json"] = json.dumps(identity).encode()
            self.assertFalse(same.parse_record("900", "base1", m).read)

    def test_the_macos_jobs_newest_record_is_read_when_the_run_moved_on(self) -> None:
        downloaded = []

        def gh(path, jq=None):
            if path.endswith("/runs/900"):
                return "base1\tmerge_group\t.github/workflows/build.yml\t3"
            return "11\treuse-record-macos\n12\treuse-record-macos-attempt-2\n13\treuse-record-macos-attempt-9"
        same.read_base_record("o/r", "900", "base1", gh=gh, gh_bytes=lambda p: downloaded.append(p))
        self.assertEqual(downloaded, ["repos/o/r/actions/artifacts/12/zip"])

    def test_the_latest_attempts_record_is_read(self) -> None:
        asked = []

        def gh(path, jq=None):
            if path.endswith("/runs/900"):
                return "base1\tmerge_group\t.github/workflows/build.yml\t3"
            asked.append(jq)
            return None
        b = same.read_base_record("o/r", "900", "base1", gh=gh, gh_bytes=lambda p: None)
        self.assertIn("startswith", asked[0])
        self.assertIn("no reuse-record-macos", b.reason)
        self.assertEqual(same.record_artifact_name(1), "reuse-record-macos")
        self.assertEqual(same.record_artifact_name(3), "reuse-record-macos-attempt-3")


if __name__ == "__main__":
    unittest.main()
