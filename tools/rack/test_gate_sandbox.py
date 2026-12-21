#!/usr/bin/env python3
"""The behaviour gate runs model-written C++, so it runs fenced in.

gate_launch() is what both the preflight and the per-module gate use. These
checks drive it with a small canary binary instead of a generated module, so
they need clang and (on macOS) sandbox-exec, but no Rack install.
"""
from __future__ import annotations

import contextlib
import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import generate

CANARY = r'''
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <unistd.h>
extern char** environ;
int main(int argc, char** argv) {
    const char* what = argv[1];
    if (!strcmp(what, "net")) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
            std::fprintf(stderr, "socket: %d\n", errno);
            return 3;
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(443);
        const char* address = argc > 2 ? argv[2] : "1.1.1.1";
        if (inet_pton(AF_INET, address, &a.sin_addr) != 1) {
            std::fprintf(stderr, "inet_pton: %d\n", errno);
            close(s);
            return 3;
        }
        int flags = fcntl(s, F_GETFL, 0);
        if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
            std::fprintf(stderr, "fcntl: %d\n", errno);
            close(s);
            return 3;
        }
        int result = connect(s, (sockaddr*)&a, sizeof a);
        if (result == 0) {
            close(s);
            return 0;
        }
        if (errno != EINPROGRESS) {
            std::fprintf(stderr, "connect: %d\n", errno);
            close(s);
            return 3;
        }
        pollfd pfd{s, POLLOUT, 0};
        result = poll(&pfd, 1, 5000);
        if (result == 0) {
            close(s);
            return 4;
        }
        if (result < 0) {
            std::fprintf(stderr, "poll: %d\n", errno);
            close(s);
            return 3;
        }
        int error = 0;
        socklen_t error_size = sizeof error;
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &error_size) < 0) {
            std::fprintf(stderr, "getsockopt: %d\n", errno);
            close(s);
            return 3;
        }
        close(s);
        if (error == 0) return 0;
        std::fprintf(stderr, "connect: %d\n", error);
        return 3;
    }
    if (!strcmp(what, "write")) return fopen(argv[2], "w") ? 0 : 3;
    if (!strcmp(what, "read")) return fopen(argv[2], "r") ? 0 : 3;
    if (!strcmp(what, "spawn")) {
        pid_t pid;
        char* av[] = {(char*)"/bin/echo", (char*)"hi", nullptr};
        return posix_spawn(&pid, "/bin/echo", nullptr, nullptr, av, environ) == 0
                   ? 0 : 3;
    }
    return 1;
}
'''


class GateEnvironmentTests(unittest.TestCase):
    def test_secrets_and_home_do_not_reach_the_gate(self):
        with tempfile.TemporaryDirectory() as scratch:
            env = {"PATH": "/usr/bin:/bin", "HOME": "/Users/someone",
                   generate.UNSANDBOXED_GATE_OPT_OUT: "1",
                   "ANTHROPIC_API_KEY": "sk-secret", "OPENAI_API_KEY": "sk-2",
                   "FORGE_CLAUDE_BIN": "/opt/claude", "LANG": "en_US.UTF-8"}
            with mock.patch.dict(os.environ, env, clear=True):
                argv, gate_env = generate.gate_launch("/bin/true", scratch)
            self.assertNotIn("ANTHROPIC_API_KEY", gate_env)
            self.assertNotIn("OPENAI_API_KEY", gate_env)
            self.assertNotIn("FORGE_CLAUDE_BIN", gate_env)
            self.assertEqual(gate_env["HOME"], os.path.realpath(scratch))
            self.assertEqual(gate_env["PATH"], "/usr/bin:/bin")
            self.assertEqual(gate_env["LANG"], "en_US.UTF-8")
            # The library path still reaches the gate, by one route or the
            # other: inside the sandbox via env, or directly without one.
            self.assertTrue(
                "DYLD_LIBRARY_PATH=" + generate.SDK in argv
                or gate_env.get("DYLD_LIBRARY_PATH") == generate.SDK)


class GateFailsClosedTests(unittest.TestCase):
    def test_no_sandbox_means_no_gate_unless_opted_out(self):
        with tempfile.TemporaryDirectory() as scratch, \
                mock.patch.object(generate, "SANDBOX_EXEC",
                                  "/nonexistent/sandbox-exec"):
            with mock.patch.dict(os.environ, {"PATH": "/usr/bin:/bin"},
                                 clear=True):
                with self.assertRaises(generate.BehaviourGateUnavailable):
                    generate.gate_launch("/bin/true", scratch)
            err = io.StringIO()
            with mock.patch.dict(os.environ,
                                 {"PATH": "/usr/bin:/bin",
                                  generate.UNSANDBOXED_GATE_OPT_OUT: "1"},
                                 clear=True), \
                    contextlib.redirect_stderr(err):
                argv, env = generate.gate_launch("/bin/true", scratch)
            self.assertEqual(argv, ["/bin/true"])
            self.assertEqual(env["DYLD_LIBRARY_PATH"], generate.SDK)
            self.assertIn("UNSANDBOXED", err.getvalue())


@unittest.skipUnless(sys.platform == "darwin" and
                     os.path.exists(generate.SANDBOX_EXEC) and
                     shutil.which("clang++"),
                     "needs macOS sandbox-exec and clang++")
class GateSandboxTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        source = os.path.join(cls.build.name, "canary.cpp")
        with open(source, "w", encoding="utf-8") as f:
            f.write(CANARY)
        cls.exe = os.path.join(cls.build.name, "canary")
        subprocess.run(["clang++", "-std=c++20", "-O1", source, "-o", cls.exe],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def run_canary(self, scratch, *args):
        argv, env = generate.gate_launch(self.exe, scratch)
        try:
            return subprocess.run(argv + list(args), capture_output=True,
                                  text=True, encoding="utf-8", env=env,
                                  timeout=10).returncode
        except subprocess.TimeoutExpired as exc:
            self.fail(f"sandboxed canary exceeded 10 seconds: {exc}")

    def test_writes_stay_in_scratch(self):
        with tempfile.TemporaryDirectory() as scratch, \
                tempfile.TemporaryDirectory() as elsewhere:
            inside = os.path.join(scratch, "ok.txt")
            outside = os.path.join(elsewhere, "escaped.txt")
            self.assertEqual(self.run_canary(scratch, "write", inside), 0)
            self.assertTrue(os.path.exists(inside))
            self.assertNotEqual(self.run_canary(scratch, "write", outside), 0)
            self.assertFalse(os.path.exists(outside))

    def run_unsandboxed(self, *args):
        try:
            return subprocess.run([self.exe, *args], capture_output=True,
                                  timeout=10).returncode
        except subprocess.TimeoutExpired:
            return 4

    def test_no_network(self):
        # Positive control first: an offline machine refuses the connect
        # with or without the sandbox, which would prove nothing.
        control = self.run_unsandboxed("net")
        if control != 0:
            self.skipTest("no network here, so a refusal or timeout would prove nothing")
        with tempfile.TemporaryDirectory() as scratch:
            self.assertEqual(self.run_canary(scratch, "net"), 3)

    def test_other_temp_files_are_not_readable(self):
        # The per-user temp and Darwin dirs, /private/tmp and other places on
        # /Volumes hold other processes' files; only the gate's own scratch
        # and the toolchain it runs from are readable.
        parents = [tempfile.gettempdir(), "/private/tmp"]
        # The per-user Darwin directory (.../0) holds other apps' state.
        darwin_user = generate._darwin_user_dir()
        if darwin_user:
            parents.append(darwin_user)
        # Another place on an external volume, beside (not inside) this
        # toolchain, which is allowed back.
        root = os.path.realpath(generate.ROOT)
        if root.startswith("/Volumes/"):
            parents.append(os.path.dirname(root))
        for parent in parents:
            with self.subTest(parent=parent):
                other = tempfile.mkdtemp(prefix="pulp-gate-other-", dir=parent)
                self.addCleanup(shutil.rmtree, other, True)
                secret = os.path.join(other, "prompt.txt")
                with open(secret, "w", encoding="utf-8") as f:
                    f.write("someone else's file")
                self.assertEqual(self.run_unsandboxed("read", secret), 0)
                with tempfile.TemporaryDirectory() as scratch:
                    self.assertNotEqual(
                        self.run_canary(scratch, "read", secret), 0)

    def test_nothing_under_home_is_readable_but_what_the_gate_needs(self):
        # The gate's output feeds the next prompt, so a readable home is a
        # way to print a secret to the model.
        home = generate._real_home()
        caches = os.path.join(home, "Library", "Caches")
        os.makedirs(caches, exist_ok=True)
        private = tempfile.mkdtemp(prefix="pulp-gate-sandbox-", dir=caches)
        self.addCleanup(shutil.rmtree, private, True)
        secret = os.path.join(private, "secret.txt")
        with open(secret, "w", encoding="utf-8") as f:
            f.write("token")
        self.assertEqual(self.run_unsandboxed("read", secret), 0)  # control
        with tempfile.TemporaryDirectory() as scratch:
            self.assertNotEqual(self.run_canary(scratch, "read", secret), 0)
            # What the gate needs stays readable: its own scratch, and this
            # toolchain.
            mine = os.path.join(scratch, "mine.txt")
            with open(mine, "w", encoding="utf-8") as f:
                f.write("ok")
            self.assertEqual(self.run_canary(scratch, "read", mine), 0)
            self.assertEqual(self.run_canary(
                scratch, "read", os.path.abspath(generate.__file__)), 0)

    def test_no_child_processes(self):
        with tempfile.TemporaryDirectory() as scratch:
            self.assertNotEqual(self.run_canary(scratch, "spawn"), 0)


if __name__ == "__main__":
    unittest.main()
