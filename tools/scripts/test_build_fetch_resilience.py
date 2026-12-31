#!/usr/bin/env python3
"""The build job fetches from the network before the build, with retries.

Two downloads used to fail the required macos check on a gate VM that briefly
lost DNS or had a transfer reset:

  * experimental/pulp-rs is built by a CMake custom command and tested by
    `cargo test` ctests. On an ephemeral VM the cargo registry cache starts
    empty, so those commands pulled ~100 crates from crates.io in the middle
    of the Build and Test steps. "Fetch pulp-rs crates" now fetches the locked
    set first, with spaced retries.
  * The pinned Chrome for Testing download retried only on the errors curl
    calls transient, which excludes a resolve failure (exit 6) and a receive
    reset (exit 56) - the two that actually happened.

  * `brew install ccache` in the macOS bootstrap reached the Homebrew API even
    on a gate VM whose golden already bakes ccache, and one failed attempt
    failed the gate.
  * The required Vellum and versioning checks installed PyYAML and fetched
    commits with a single unretried pip or git call.
  * A server that accepted the connection and then said nothing held a download
    for as long as the job lasted, so no retry ever started.

The cargo and ccache cases run the step's real script, taken out of build.yml,
with stubs first on PATH that fail a set number of attempts, so the retry, the
opt-in offline export and the exhaustion behaviour are exercised rather than
restated. tools/ci/net-retry.sh is driven the same way. The ordering, curl-flag
and required-workflow cases are structural because the property IS the
structure: which step runs first, which flags curl receives, and whether a
network command goes through a retry.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import stat
import subprocess
import tempfile
import textwrap
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import yaml

REPO = Path(__file__).resolve().parents[2]
WORKFLOW = REPO / ".github/workflows/build.yml"
NET_RETRY = REPO / "tools/ci/net-retry.sh"
CARGO_STEP = "Fetch pulp-rs crates"
CCACHE_STEP = "Install ccache (macOS)"
# Workflows that post required contexts and fetch from the network. Each pip
# install or git fetch/clone in them must go through tools/ci/net-retry.sh, or
# sit in a step that carries its own `for attempt` loop (a job that runs the
# protected base commit's tools cannot rely on a helper the workflow names).
REQUIRED_FETCH_WORKFLOWS = (
    "vellum-freeze-check.yml",
    "vellum-trusted-gate.yml",
    "version-skill-check.yml",
)
NETWORK_COMMAND = re.compile(r"(^|[\s;&|(])(pip3? install|-m pip install|git fetch|git clone)\s")
CHROME_STEP = "Install pinned Chrome for browser-source fidelity (macOS ARM64)"
# Steps that run cargo against experimental/pulp-rs: the CMake custom command
# in Build and the `cargo test` ctests in either test step.
CARGO_CONSUMERS = ("Build", "Test (non-Windows)", "Test fast deterministic tier (pull request head)")


def _build_steps() -> list[dict]:
    workflow = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))
    return workflow["jobs"]["build"]["steps"]


def _step(name: str) -> dict:
    for step in _build_steps():
        if step.get("name") == name:
            return step
    raise AssertionError(f"build.yml's build job declares no step named {name!r}")


def _run_cargo_step(fail_attempts: int, offline_var: str | None) -> tuple[subprocess.CompletedProcess, str, list[str]]:
    """Run the real step script with a stub cargo that fails `fail_attempts` times."""
    script = _step(CARGO_STEP)["run"]
    with tempfile.TemporaryDirectory() as tmp:
        tmpdir = Path(tmp)
        bindir = tmpdir / "bin"
        bindir.mkdir()
        calls = tmpdir / "calls"
        counter = tmpdir / "count"
        counter.write_text("0")
        stub = bindir / "cargo"
        stub.write_text(
            textwrap.dedent(
                f"""\
                #!/bin/bash
                echo "$*" >> {calls}
                n=$(( $(cat {counter}) + 1 ))
                echo "$n" > {counter}
                [ "$n" -gt {fail_attempts} ]
                """
            )
        )
        stub.chmod(stub.stat().st_mode | stat.S_IXUSR)
        github_env = tmpdir / "github_env"
        github_env.write_text("")
        env = {
            "PATH": f"{bindir}:/usr/bin:/bin",
            "HOME": str(tmpdir),
            "GITHUB_ENV": str(github_env),
            "PULP_CARGO_FETCH_RETRY_DELAY_SECS": "0",
        }
        if offline_var is not None:
            env["PULP_CARGO_NET_OFFLINE"] = offline_var
        proc = subprocess.run(
            ["bash", "-c", script],
            cwd=REPO,
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        recorded = calls.read_text().splitlines() if calls.exists() else []
        return proc, github_env.read_text(), recorded


class CargoFetchStep(unittest.TestCase):
    def test_fetches_the_pulp_rs_lockfile(self) -> None:
        proc, github_env, calls = _run_cargo_step(fail_attempts=0, offline_var="0")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(calls, ["fetch --manifest-path experimental/pulp-rs/Cargo.toml"])
        self.assertTrue((REPO / "experimental/pulp-rs/Cargo.lock").is_file())
        # Offline is opt-in: the default leaves later cargo calls untouched.
        self.assertNotIn("CARGO_NET_OFFLINE", github_env)

    def test_retries_a_transient_failure(self) -> None:
        proc, _, calls = _run_cargo_step(fail_attempts=2, offline_var="0")
        self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
        self.assertEqual(len(calls), 3)
        self.assertEqual(proc.stdout.count("::warning::cargo fetch attempt"), 2)

    def test_exhaustion_warns_and_does_not_fail_the_job(self) -> None:
        proc, github_env, calls = _run_cargo_step(fail_attempts=99, offline_var="1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(len(calls), 3)
        self.assertIn("could not fetch", proc.stdout)
        # Never declare offline when the crates are not known to be on disk:
        # later cargo calls must be able to recover once the network returns.
        self.assertNotIn("CARGO_NET_OFFLINE", github_env)

    def test_opt_in_offline_after_a_successful_fetch(self) -> None:
        proc, github_env, _ = _run_cargo_step(fail_attempts=1, offline_var="1")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("CARGO_NET_OFFLINE=true", github_env.splitlines())

    def test_offline_opt_in_reads_the_repo_variable(self) -> None:
        env = _step(CARGO_STEP).get("env", {})
        self.assertIn("vars.PULP_CARGO_NET_OFFLINE", env.get("PULP_CARGO_NET_OFFLINE", ""))
        self.assertIn("'0'", env.get("PULP_CARGO_NET_OFFLINE", ""))

    def test_runs_before_every_cargo_consumer(self) -> None:
        names = [step.get("name") for step in _build_steps()]
        fetch = names.index(CARGO_STEP)
        present = [name for name in CARGO_CONSUMERS if name in names]
        self.assertIn("Build", present)
        for name in present:
            self.assertLess(fetch, names.index(name), f"{CARGO_STEP!r} must run before {name!r}")


class ChromeDownloadStep(unittest.TestCase):
    def _curl_args(self) -> str:
        run = _step(CHROME_STEP)["run"]
        joined = re.sub(r"\\\n\s*", " ", run)
        lines = [line for line in joined.splitlines() if re.match(r"\s*curl\s", line)]
        self.assertEqual(len(lines), 1, "expected exactly one curl invocation in the Chrome step")
        return lines[0]

    def test_resolve_and_reset_failures_are_retried(self) -> None:
        args = self._curl_args()
        self.assertIn("--retry-all-errors", args)
        match = re.search(r"--retry (\d+)", args)
        self.assertIsNotNone(match)
        self.assertGreaterEqual(int(match.group(1)), 5)
        self.assertRegex(args, r"--retry-delay \d+")

    def test_retried_bytes_are_still_hash_checked(self) -> None:
        self.assertIn("shasum -a 256", _step(CHROME_STEP)["run"])


class NoUnretriedCurlInTheBuildJob(unittest.TestCase):
    def test_every_curl_names_retry_all_errors(self) -> None:
        offenders = []
        for step in _build_steps():
            run = re.sub(r"\\\n\s*", " ", step.get("run") or "")
            for line in run.splitlines():
                code = line.split("#", 1)[0]
                if re.search(r"(^|[\s;&|(])curl\s", code) and "--retry-all-errors" not in code:
                    offenders.append(f"{step.get('name')}: {code.strip()[:120]}")
        self.assertEqual(offenders, [], "a curl in the build job lacks --retry-all-errors")

    def test_every_curl_gives_up_on_silence(self) -> None:
        seen, offenders = 0, []
        for step in _build_steps():
            run = re.sub(r"\\\n\s*", " ", step.get("run") or "")
            for line in run.splitlines():
                code = line.split("#", 1)[0]
                if not re.search(r"(^|[\s;&|(])curl\s", code):
                    continue
                seen += 1
                if not re.search(r"--max-time [1-9]|--speed-limit [1-9]\d* --speed-time [1-9]", code):
                    offenders.append(f"{step.get('name')}: {code.strip()[:120]}")
        self.assertGreaterEqual(seen, 1)
        self.assertEqual(offenders, [], "add --speed-limit 1 --speed-time 60")


CMAKE_DOWNLOAD = re.compile(
    r"\b(FetchContent_Declare|ExternalProject_Add|file)\s*\(((?:[^()\"]|\"(?:\\\\.|[^\"\\\\])*\")*)\)", re.IGNORECASE)


def _cmake_downloads(text: str) -> list[tuple[str, bool]]:
    """(arguments, has a limit) of every direct archive or file download."""
    text = re.sub(r"(?m)(^|\s)#.*$", r"\1", text)
    found = []
    for command, arguments in CMAKE_DOWNLOAD.findall(text):
        words = arguments.split()
        if words[:1] == ["DOWNLOAD"] if command.lower() == "file" else "URL" in words:
            limited = re.search(r"\b(INACTIVITY_)?TIMEOUT\s+[1-9]", arguments) is not None
            found.append((" ".join(words)[:100], limited))
    return found


class _SilentServer(ThreadingHTTPServer):
    """Accepts every request and never answers."""

    daemon_threads = True

    def __init__(self) -> None:
        super().__init__(("127.0.0.1", 0), _SilentHandler)
        self.requests = 0
        self.asked, self.stop = threading.Event(), threading.Event()
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def close(self) -> None:
        self.stop.set()
        self.shutdown()
        self.server_close()


class _SilentHandler(BaseHTTPRequestHandler):
    def log_message(self, *arguments: object) -> None:
        pass

    def do_GET(self) -> None:  # noqa: N802 - the name http.server calls
        self.server.requests += 1
        self.server.asked.set()
        self.server.stop.wait()


class SilentConnections(unittest.TestCase):
    """A download whose server has gone silent ends, so that a retry can start."""

    def _environment(self, **extra: str) -> dict[str, str]:
        kept = {k: v for k, v in os.environ.items()
                if not k.startswith("GIT_") and not k.lower().endswith("_proxy")}
        return {**kept, "GIT_TERMINAL_PROMPT": "0", **extra}

    def _run(self, command: list[str], server: _SilentServer, seconds: int, **extra: str) -> int | None:
        """The exit status, or None when it still waits `seconds` after its first request."""
        process = subprocess.Popen(command, env=self._environment(**extra), cwd=REPO,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.assertTrue(server.asked.wait(60), "the command never reached the server")
        try:
            return process.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            server.close()
            process.wait()
            return None

    def test_every_direct_cmake_download_has_a_limit(self) -> None:
        listing = subprocess.run(["git", "-C", str(REPO), "ls-files", "-z", "*CMakeLists.txt", "*.cmake"],
                                 check=True, capture_output=True, text=True,
                                 encoding="utf-8").stdout.split("\0")[:-1]
        found = [(path, *download) for path in listing
                 for download in _cmake_downloads((REPO / path).read_text(encoding="utf-8"))]
        self.assertGreaterEqual(len(found), 4)  # control: the search finds what the tree has
        self.assertEqual([entry[:2] for entry in found if not entry[2]], [], "add INACTIVITY_TIMEOUT 60")

    def test_the_search_sees_a_missing_limit(self) -> None:
        for text in ('file(DOWNLOAD "https://x/a(1)" "${b}" TLS_VERIFY ON)',
                     'FetchContent_Declare(a\n  URL https://x/a # INACTIVITY_TIMEOUT 60\n)',
                     'FetchContent_Declare(a URL https://x/a INACTIVITY_TIMEOUT 0)'):
            with self.subTest(text=text):
                self.assertEqual([limited for _, limited in _cmake_downloads(text)], [False])

    def test_the_dependency_module_limits_git(self) -> None:
        cmake = shutil.which("cmake")
        if cmake is None:
            self.skipTest("needs CMake")
        with tempfile.TemporaryDirectory() as tmp:
            script = Path(tmp) / "print.cmake"
            script.write_text(
                f'include("{REPO.as_posix()}/tools/cmake/PulpFetchContent.cmake")\n'
                'message("$ENV{GIT_HTTP_LOW_SPEED_LIMIT} $ENV{GIT_HTTP_LOW_SPEED_TIME}")\n', encoding="utf-8")
            for extra, expected in (({}, "1 60"), ({"GIT_HTTP_LOW_SPEED_TIME": "7"}, "1 7")):
                with self.subTest(extra=extra):
                    proc = subprocess.run([cmake, "-P", str(script)], env=self._environment(**extra),
                                          capture_output=True, text=True, encoding="utf-8", timeout=60)
                    self.assertEqual((proc.returncode, proc.stderr.strip()), (0, expected))

    def test_a_silent_clone_ends_during_configure(self) -> None:
        cmake = shutil.which("cmake")
        if cmake is None:
            self.skipTest("needs CMake")
        for module, ends in ((True, True), (False, False)):  # the second is the control
            with self.subTest(module=module), tempfile.TemporaryDirectory() as tmp:
                server = _SilentServer()
                self.addCleanup(server.close)
                line = f'include("{REPO.as_posix()}/tools/cmake/PulpFetchContent.cmake")\n' if module else ""
                (Path(tmp) / "CMakeLists.txt").write_text(
                    "cmake_minimum_required(VERSION 3.24)\nproject(t NONE)\n" + line +
                    "include(FetchContent)\nFetchContent_Declare(d GIT_REPOSITORY "
                    f"http://127.0.0.1:{server.server_port}/d.git GIT_TAG main)\nFetchContent_MakeAvailable(d)\n",
                    encoding="utf-8")
                extra = {"GIT_HTTP_LOW_SPEED_TIME": "1"} if module else {}
                status = self._run([cmake, "-S", tmp, "-B", f"{tmp}/build"], server, 120 if module else 5, **extra)
                self.assertEqual(status is not None, ends)
                if ends:
                    self.assertNotEqual(status, 0)
                    self.assertGreaterEqual(server.requests, 2, "the clone was not retried")

    def test_net_retry_ends_a_silent_fetch(self) -> None:
        for wrapped in (True, False):  # the second is the control
            with self.subTest(wrapped=wrapped):
                server = _SilentServer()
                self.addCleanup(server.close)
                command = ["git", "ls-remote", f"http://127.0.0.1:{server.server_port}/d.git"]
                extra = {}
                if wrapped:
                    command = ["bash", str(NET_RETRY), *command]
                    extra = {"GIT_HTTP_LOW_SPEED_TIME": "1", "PULP_NET_RETRY_DELAY_SECS": "0"}
                status = self._run(command, server, 60 if wrapped else 3, **extra)
                self.assertEqual(status, 128 if wrapped else None)
                if wrapped:
                    self.assertGreaterEqual(server.requests, 3)


def _stub(bindir: Path, name: str, body: str) -> None:
    path = bindir / name
    path.write_text("#!/bin/bash\n" + textwrap.dedent(body))
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


def _failing_stub(
    bindir: Path, name: str, calls: Path, fail_attempts: int, rc: int = 7, counted: str = ""
) -> None:
    """A stub that records its argv and fails its first `fail_attempts` calls.

    With `counted`, only calls whose first argument is `counted` can fail; the
    rest succeed without consuming an attempt.
    """
    counter = bindir.parent / f"{name}.count"
    counter.write_text("0")
    only = f'[ "$1" = "{counted}" ] || exit 0' if counted else ""
    _stub(
        bindir,
        name,
        f"""\
        printf '%s|' "$0" "$@" >> {calls}; echo >> {calls}
        {only}
        n=$(( $(cat {counter}) + 1 ))
        echo "$n" > {counter}
        [ "$n" -gt {fail_attempts} ] || exit {rc}
        """,
    )


class NetRetryHelper(unittest.TestCase):
    def _run(self, fail_attempts: int, *args: str) -> tuple[subprocess.CompletedProcess, list[str]]:
        with tempfile.TemporaryDirectory() as tmp:
            bindir = Path(tmp) / "bin"
            bindir.mkdir()
            calls = Path(tmp) / "calls"
            _failing_stub(bindir, "fetchy", calls, fail_attempts)
            proc = subprocess.run(
                ["bash", str(NET_RETRY), *args],
                env={"PATH": f"{bindir}:/usr/bin:/bin", "PULP_NET_RETRY_DELAY_SECS": "0"},
                capture_output=True, text=True, timeout=60,
            )
            recorded = calls.read_text().splitlines() if calls.exists() else []
            return proc, recorded

    def test_first_success_runs_once(self) -> None:
        proc, calls = self._run(0, "fetchy", "a")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(len(calls), 1)
        self.assertNotIn("::warning::", proc.stdout)

    def test_retries_a_transient_failure(self) -> None:
        proc, calls = self._run(2, "fetchy")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(len(calls), 3)
        self.assertEqual(proc.stdout.count("::warning::fetchy attempt"), 2)

    def test_exhaustion_returns_the_commands_own_status(self) -> None:
        proc, calls = self._run(99, "fetchy")
        self.assertEqual(proc.returncode, 7)
        self.assertEqual(len(calls), 3)
        self.assertIn("::error::fetchy failed after 3 attempts (exit 7)", proc.stdout)

    def test_arguments_pass_through_verbatim_and_are_not_echoed(self) -> None:
        proc, calls = self._run(1, "fetchy", "has space", "https://token@example/x")
        self.assertEqual(proc.returncode, 0)
        self.assertTrue(all(call.endswith("|has space|https://token@example/x|") for call in calls))
        self.assertNotIn("token@", proc.stdout + proc.stderr)

    def test_no_command_is_a_usage_error(self) -> None:
        proc = subprocess.run(["bash", str(NET_RETRY)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 2)


class RequiredWorkflowFetchesRetry(unittest.TestCase):
    def test_every_pip_and_git_fetch_is_retried(self) -> None:
        offenders, seen = [], 0
        for name in REQUIRED_FETCH_WORKFLOWS:
            workflow = yaml.safe_load((REPO / ".github/workflows" / name).read_text(encoding="utf-8"))
            for job_name, job in workflow["jobs"].items():
                for step in job.get("steps", []):
                    run = step.get("run") or ""
                    has_loop = re.search(r"^\s*for attempt in ", run, re.MULTILINE) is not None
                    for line in re.sub(r"\\\n\s*", " ", run).splitlines():
                        code = line.split("#", 1)[0]
                        if not NETWORK_COMMAND.search(code):
                            continue
                        seen += 1
                        if "tools/ci/net-retry.sh" in code or has_loop:
                            continue
                        offenders.append(f"{name}:{job_name}:{step.get('name')}: {code.strip()[:120]}")
        # The control: the scan must actually find the fetches it polices.
        self.assertGreaterEqual(seen, 8, "the scan no longer sees the required workflows' fetches")
        self.assertEqual(offenders, [], "a pip or git fetch in a required workflow is not retried")

    def test_the_scanner_flags_a_bare_fetch(self) -> None:
        for code in ("git fetch --no-tags origin main", "python3 -m pip install pyyaml", "pip install x"):
            self.assertIsNotNone(NETWORK_COMMAND.search(code), code)
        self.assertIsNone(NETWORK_COMMAND.search("echo pip-installed"))


class MacosCcacheStep(unittest.TestCase):
    def _run(self, ccache_present: bool, brew_failures: int) -> tuple[subprocess.CompletedProcess, list[str]]:
        script = _step(CCACHE_STEP)["run"]
        with tempfile.TemporaryDirectory() as tmp:
            bindir = Path(tmp) / "bin"
            bindir.mkdir()
            calls = Path(tmp) / "calls"
            _failing_stub(bindir, "brew", calls, brew_failures, counted="install")
            if ccache_present:
                _stub(bindir, "ccache", "echo 'ccache version 4.11'\n")
            proc = subprocess.run(
                ["bash", "-e", "-o", "pipefail", "-c", script],
                env={"PATH": f"{bindir}:/usr/bin:/bin", "PULP_BREW_RETRY_DELAY_SECS": "0"},
                capture_output=True, text=True, timeout=60,
            )
            recorded = calls.read_text().splitlines() if calls.exists() else []
            return proc, [call.split("|", 1)[1] for call in recorded]

    def test_an_installed_ccache_never_reaches_brew(self) -> None:
        proc, calls = self._run(ccache_present=True, brew_failures=99)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(calls, [])
        self.assertIn("ccache already installed: ccache version 4.11", proc.stdout)

    def test_a_failed_install_updates_and_retries(self) -> None:
        proc, calls = self._run(ccache_present=False, brew_failures=2)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(
            calls,
            ["install|ccache|", "update|--quiet|", "install|ccache|", "update|--quiet|", "install|ccache|"],
        )

    def test_exhaustion_fails_the_step(self) -> None:
        proc, calls = self._run(ccache_present=False, brew_failures=99)
        self.assertEqual(proc.returncode, 1)
        self.assertEqual(calls.count("install|ccache|"), 6)
        self.assertIn("::error::brew install ccache failed after 6 attempts", proc.stdout)


SEED_STEP = "Seed the checkout from the host git mirror (tartci macOS)"


def _git(*args: str, cwd: Path | None = None) -> str:
    return subprocess.run(
        ["git", *args], cwd=cwd, check=True, capture_output=True, text=True,
        env={**os.environ, "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
             "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"},
    ).stdout.strip()


class HostGitMirrorSeed(unittest.TestCase):
    """The seed adds the host mirror as an alternate only when it is usable."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.cache = self.tmp / "cache"
        self.mirror = self.cache / "git/Owner/repo.git"
        src = self.tmp / "src"
        _git("init", "--quiet", "-b", "main", str(src))
        (src / "f").write_text("x")
        _git("add", "f", cwd=src)
        _git("commit", "--quiet", "-m", "one", cwd=src)
        self.head = _git("rev-parse", "HEAD", cwd=src)
        _git("clone", "--quiet", "--bare", str(src), str(self.mirror))
        _git("repack", "-a", "-d", "-q", cwd=self.mirror)
        self.workspace = self.tmp / "ws"
        self.workspace.mkdir()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run(self, cache: str | None) -> subprocess.CompletedProcess:
        env = {"PATH": os.environ["PATH"], "HOME": str(self.tmp),
               "GITHUB_WORKSPACE": str(self.workspace),
               "GITHUB_REPOSITORY": "Owner/repo",
               "GITHUB_SERVER_URL": "https://github.com"}
        if cache is not None:
            env["TARTCI_ARTIFACT_CACHE"] = cache
        return subprocess.run(["bash", "-e", "-c", _step(SEED_STEP)["run"]],
                              env=env, capture_output=True, text=True, timeout=60)

    def test_a_usable_mirror_becomes_the_checkout_alternate(self) -> None:
        proc = self._run(str(self.cache))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual((self.workspace / ".git/objects/info/alternates").read_text(),
                         f"{self.mirror}/objects\n")
        # checkout@v5 keeps the repository only when this URL matches its own.
        self.assertEqual(_git("config", "--local", "--get", "remote.origin.url", cwd=self.workspace),
                         "https://github.com/Owner/repo")
        _git("cat-file", "-e", f"{self.head}^{{commit}}", cwd=self.workspace)
        self.assertIn(f"mirror_main={self.head}", proc.stdout)

    def test_no_cache_or_no_mirror_leaves_the_workspace_alone(self) -> None:
        for cache in (None, "", str(self.tmp / "absent")):
            with self.subTest(cache=cache):
                proc = self._run(cache)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual(list(self.workspace.iterdir()), [])

    def test_a_populated_workspace_is_never_touched(self) -> None:
        (self.workspace / "keep").write_text("warm")
        proc = self._run(str(self.cache))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual([p.name for p in self.workspace.iterdir()], ["keep"])

    def test_an_unreadable_mirror_removes_the_seed(self) -> None:
        _git("update-ref", "-d", "refs/heads/main", cwd=self.mirror)
        proc = self._run(str(self.cache))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("removing the seed", proc.stdout)
        self.assertFalse((self.workspace / ".git").exists())

    def test_the_seed_runs_before_checkout(self) -> None:
        names = [step.get("name") or step.get("uses") for step in _build_steps()]
        self.assertLess(names.index(SEED_STEP), names.index("actions/checkout@v7.0.1"))


class ChromeArtifactCache(unittest.TestCase):
    """The Chrome step takes the pinned archive from the cache only when it matches."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.payload = b"chrome archive"
        self.sha = hashlib.sha256(self.payload).hexdigest()
        script = _step(CHROME_STEP)["run"]
        pinned = re.search(r"expected=([0-9a-f]{64})", script).group(1)
        # The real digest names the real archive; substitute the test payload's.
        self.script = script.replace(pinned, self.sha)
        self.bin = self.tmp / "bin"
        self.bin.mkdir()
        self.calls = self.tmp / "curl.calls"
        _stub(self.bin, "curl", f"""\
            echo "$*" >> {self.calls}
            while [ "$#" -gt 0 ]; do [ "$1" = "--output" ] && out="$2"; shift; done
            printf '%s' "{self.payload.decode()}" > "$out"
            """)
        _stub(self.bin, "unzip", """\
            while [ "$#" -gt 0 ]; do [ "$1" = "-d" ] && d="$2"; shift; done
            app="$d/chrome-mac-arm64/Google Chrome for Testing.app/Contents/MacOS"
            mkdir -p "$app" && printf '#!/bin/sh\\n' > "$app/Google Chrome for Testing"
            chmod +x "$app/Google Chrome for Testing"
            """)
        self.cache = self.tmp / "cache"
        (self.cache / "sha256").mkdir(parents=True)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run(self, cache: str | None) -> subprocess.CompletedProcess:
        runner_temp = self.tmp / "rt"
        shutil.rmtree(runner_temp, ignore_errors=True)
        runner_temp.mkdir()
        env = {"PATH": f"{self.bin}:/usr/bin:/bin", "RUNNER_TEMP": str(runner_temp),
               "GITHUB_ENV": str(self.tmp / "github_env")}
        if cache is not None:
            env["TARTCI_ARTIFACT_CACHE"] = cache
        return subprocess.run(["bash", "-c", self.script], env=env,
                              capture_output=True, text=True, timeout=60)

    def test_a_matching_blob_skips_the_download(self) -> None:
        (self.cache / "sha256" / self.sha).write_bytes(self.payload)
        proc = self._run(str(self.cache))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("gate-artifact: chrome source=cache", proc.stdout)
        self.assertFalse(self.calls.exists())

    def test_no_cache_downloads(self) -> None:
        for cache in (None, str(self.cache)):
            with self.subTest(cache=cache):
                self.calls.unlink(missing_ok=True)
                proc = self._run(cache)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertIn("gate-artifact: chrome source=network", proc.stdout)
                self.assertTrue(self.calls.exists())

    def test_a_corrupt_blob_falls_back_to_the_download(self) -> None:
        (self.cache / "sha256" / self.sha).write_bytes(b"rot")
        proc = self._run(str(self.cache))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("source=network", proc.stdout)
        self.assertTrue(self.calls.exists())
BREW_UPDATE_STEP = "brew update (macOS)"


class MacosBrewUpdateStep(unittest.TestCase):
    """The update runs only when a later step will actually `brew install`."""

    def _run(self, present: tuple[str, ...]) -> tuple[subprocess.CompletedProcess, list[str]]:
        script = _step(BREW_UPDATE_STEP)["run"]
        with tempfile.TemporaryDirectory() as tmp:
            bindir = Path(tmp) / "bin"
            bindir.mkdir()
            calls = Path(tmp) / "calls"
            _failing_stub(bindir, "brew", calls, 0, counted="update")
            for tool in present:
                _stub(bindir, tool, "exit 0\n")
            proc = subprocess.run(
                ["bash", "-e", "-c", script],
                env={"PATH": f"{bindir}:/usr/bin:/bin"},
                capture_output=True, text=True, timeout=60,
            )
            recorded = calls.read_text().splitlines() if calls.exists() else []
            return proc, [call.split("|", 1)[1] for call in recorded]

    def test_baked_tools_skip_the_update(self) -> None:
        proc, calls = self._run(("ccache", "ninja"))
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(calls, [])
        self.assertIn("skipping brew update", proc.stdout)

    def test_a_missing_tool_still_updates(self) -> None:
        for present in (("ccache",), ("ninja",), ()):
            with self.subTest(present=present):
                proc, calls = self._run(present)
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                self.assertEqual(calls, ["update|--quiet|"])

    def test_every_brew_install_is_guarded_by_the_update_skip(self) -> None:
        guard = set(re.findall(r"command -v (\w+)", _step(BREW_UPDATE_STEP)["run"]))
        installed = set()
        for step in _build_steps():
            installed.update(re.findall(r"brew install (\w+)", step.get("run") or ""))
        # The control: the scan must see the installs it exists to police.
        self.assertTrue({"ccache", "ninja"} <= installed, installed)
        self.assertEqual(installed - guard, set(),
                         "a step installs with brew a tool the update skip does not check")


if __name__ == "__main__":
    unittest.main()
