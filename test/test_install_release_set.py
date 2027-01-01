"""Exercise the public shell installer outside a checkout with a local archive."""

import os
import shlex
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

INSTALLER = Path(__file__).resolve().parents[1] / "tools/install/install.sh"
VERSION = "1.310.0"
TOOLS = ("pulp", "pulp-cpp", "pulp-mcp")
LAUNCHER = """#!/bin/sh
echo "$*" >> "$HOME/requests"
case "$*" in
    --version) echo 1.310.0 ;;
    "sdk install --version 1.310.0") test "$STATE" != failed ;;
    "sdk status")
        echo '  v1.309.0 (downloaded)'
        case "$STATE" in
          old) exit 0 ;;
          local) echo '  v1.310.0 (local build, darwin-arm64)' ;;
          suffix) echo '  v1.310.0-dev (downloaded)' ;;
          bad-status) echo '  v1.310.0 (downloaded)'; exit 3 ;;
          *) echo '  v1.310.0 (downloaded)' ;;
        esac ;;
    *) exit 44 ;;
esac
"""
CPP = '#!/bin/sh\ntest "$1" = version || exit 42\necho "Pulp SDK version: 1.310.0"\n'
SERVER = '#!/bin/sh\ntest "$1" = --version || exit 43\necho "pulp-mcp 1.310.0"\n'


class ReleaseInstall(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="Pulp's release ")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name).resolve()
        self.dest = self.home / "tools" / "bin"
        self.dest.mkdir(parents=True)
        self.payload = self.home / "release"
        self.payload.mkdir()
        for name, content in zip(TOOLS, (LAUNCHER, CPP, SERVER)):
            self.executable(self.payload / name, content)
            self.executable(self.dest / name, f"#!/bin/sh\necho old-{name}\n")
        self.before = self.identities()
        (self.home / ".zshrc").write_text("# untouched\n", encoding="utf-8")
        self.traps = self.home / "stubs"
        self.traps.mkdir()
        self.stage = self.dest / ".pulp-install"
        self.executable(self.traps / "sync", "#!/bin/sh\nexit 0\n")
        self.executable(self.traps / "mktemp", '''#!/bin/sh
if [ "$#" = 1 ] && [ "$1" = -d ]; then set -- -d "$TMPDIR/tmp.XXXXXXXX"; fi
exec /usr/bin/mktemp "$@"
''')
        for cmd in ("curl", "launchctl", "security", "sudo", "open"):
            self.executable(self.traps / cmd, '#!/bin/sh\necho "$0" >> "$HOME/unexpected"\nexit 88\n')

    @staticmethod
    def executable(path, content):
        path.write_text(content, encoding="utf-8")
        path.chmod(0o755)

    def identities(self):
        return [(p.stat().st_ino, p.stat().st_mode, p.read_bytes()) if p.exists() else None
                for p in (self.dest / t for t in TOOLS)]

    def install(self, state="skip", version="latest", modify=False, overrides=None, args=()):
        archive = self.home / "release.tar.gz"
        with tarfile.open(archive, "w:gz") as package:
            for entry in self.payload.iterdir():
                package.add(entry, arcname=entry.name)
        env = dict(HOME=str(self.home), TMPDIR=str(self.home), PATH=f"{self.traps}:/usr/bin:/bin:/usr/sbin",
                   PULP_INSTALL_DIR=str(self.dest), PULP_INSTALL_ARCHIVE=str(archive),
                   PULP_NO_MODIFY_PATH=str(int(not modify)), PULP_SKIP_SDK_INSTALL=str(int(state == "skip")),
                   PULP_VERSION=version, PULP_AUDIO_DEVICE="null", STATE=state, SHELL="/bin/sh")
        env.update(overrides or {})
        shell = os.environ.get("PULP_INSTALL_TEST_SHELL", "/bin/sh")
        p = subprocess.run([shell, INSTALLER, *args], stdin=subprocess.DEVNULL, env=env, cwd=self.home,
                           capture_output=True, text=True, encoding="utf-8", timeout=25)
        self.assertFalse((self.home / "unexpected").exists())
        self.assertEqual((self.home / ".zshrc").read_text(encoding="utf-8"), "# untouched\n")
        return p

    def test_earlier_release_on_path(self):
        # Keep an existing order, a user's MCP override and a rollback setting.
        old = self.traps / "pulp"
        marker = self.home / "started"
        # An old version probe used a private HOME. Keep the marker outside it.
        trap = f'#!/bin/sh\nprintf "%s\\n" "$0" >> {shlex.quote(str(marker))}\nexit 77\n'
        for name in TOOLS:
            self.executable(self.traps / name, trap)
        rcfile = self.home / ".profile"
        keep = "export PATH=" + shlex.quote(str(self.traps)) + ":" + shlex.quote(str(self.dest)) + ':$PATH\n'
        keep += "export PULP_MCP_BINARY='/my own/server'\n"
        rcfile.write_text(keep, encoding="utf-8")
        for modify in (False, True):
            with self.subTest(modify=modify):
                p = self.install(modify=modify, overrides={
                    "PULP_USE_CPP": "1", "PULP_RS_CPP_BINARY": "/unused/engine",
                    "PULP_RS_CLI_VERSION": "9.9.9", "PULP_MCP_BINARY": "/my own/server",
                })
                self.assertEqual(p.returncode, 0, p.stderr)
                self.assertIn("PATH selects", p.stderr)
                self.assertIn(f"{old} (version unknown)", p.stderr)
                self.assertFalse(marker.exists(), p.stderr)
                self.assertIn(f"{self.dest / 'pulp'} ({VERSION})", p.stderr)
                self.assertIn("PULP_MCP_BINARY selects /my own/server", p.stderr)
                self.assertIn(str(self.dest / "pulp-mcp"), p.stderr)
                self.assertNotIn("9.9.9", p.stderr)
                self.assertNotIn("export PULP_MCP_BINARY=", p.stdout)
                self.assertEqual(rcfile.read_text(encoding="utf-8"), keep)
                self.assertNotIn(" upgrade --install", p.stdout)
                use = next(line[5:] for line in p.stderr.splitlines() if line.startswith("Run: "))
                words = shlex.split(use)
                self.assertEqual(words, ["/usr/bin/env", "-u", "PULP_USE_CPP", "-u", "PULP_RS_CLI_VERSION",
                                         "-u", "PULP_RS_CPP_BINARY", str(self.dest / "pulp"), "--version"])
                result = subprocess.run(["/bin/sh", "-c", use], cwd=self.home, capture_output=True,
                                        text=True, env={"HOME": str(self.home), "PATH": "/usr/bin:/bin"},
                                        timeout=5, check=True, encoding="utf-8")
                self.assertEqual(result.stdout.strip(), VERSION)
                self.assertFalse(marker.exists())
        control = subprocess.run([old, "--version"], env={"HOME": str(self.home)}, timeout=5)
        self.assertEqual(control.returncode, 77)
        self.assertEqual(marker.read_text(encoding="utf-8").strip(), str(old))

    def test_path_alias_or_no_winner(self):
        alias = self.traps / "pulp"
        for kind in ("absent", "symlink", "hardlink"):
            with self.subTest(kind=kind):
                if kind == "symlink":
                    alias.symlink_to(self.dest / "pulp")
                elif kind == "hardlink":
                    os.link(self.dest / "pulp", alias)
                p = self.install()
                self.assertEqual(p.returncode, 0, p.stderr)
                # A hard link can still name the old executable after replacement.
                shadow = alias.exists() and not alias.samefile(self.dest / "pulp")
                self.assertEqual("PATH selects" in p.stderr, shadow)
                line = next(line for line in p.stdout.splitlines() if " doctor " in line)
                self.assertEqual(shlex.split(line, comments=True), [str(self.dest / "pulp"), "doctor"])
                alias.unlink(missing_ok=True)

    def test_path_only_and_legacy_winners(self):
        # Never execute an arbitrary launcher found on PATH for this diagnostic.
        old = self.traps / "pulp"
        self.executable(old, '#!/bin/sh\necho called >> "$0.ran"\nexit 42\n')
        p = self.install()
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn(f"{old} (version unknown)", p.stderr)
        self.assertFalse((self.traps / "pulp.ran").exists())
        self.executable(self.traps / "pulp-cpp", CPP)
        self.executable(self.traps / "pulp-mcp", SERVER)
        self.executable(old, '#!/bin/sh\necho "unrecognized option --version"\nexit 2\n')
        p = self.install()
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn(f"{old} (version unknown)", p.stderr)
        self.assertNotIn("unrecognized option", p.stderr)
        self.assertIn(f"{self.dest / 'pulp'} ({VERSION})", p.stderr)

    def test_profile_matches_complete_elements_without_evaluation(self):
        sh = shlex.quote(str(self.dest))
        fish = "'" + str(self.dest).replace("'", "\\'") + "'"
        for shell, statement, already in [
            ("sh", f"export PATH={sh}-old:$PATH", False),
            ("sh", f"PATH={sh}/preview:$PATH", False),
            ("sh", f"export PATH=/bin  # {self.dest}", False),
            ("sh", f'export PATH="$PATH:{self.dest}"', True),
            ("sh", f'export PATH={sh}:$(touch "$HOME/unexpected")', True),
            ("fish", f"set -gx PATH {fish}-old $PATH", False),
            ("fish", f"set -gx PATH $PATH {fish}", True),
            ("fish", f"set -gx PATH /usr/bin # {fish}", False),
            ("sh", f"export PATH=/bin; echo {sh}", False),
            ("sh", f'export PATH="{self.dest}:$PATH"', True),
            ("sh", f'export PATH="{self.dest} #1":$PATH', False),
            ("sh", f'export PATH="{self.dest}"-old:$PATH', False),
            ("fish", f"set -gx PATH {fish}/preview $PATH", False),
            ("sh", f'export PATH="${{TOOLS:-/usr/bin:{self.dest}:/bin}}:$PATH"', False),
            ("sh", f'export PATH="{self.dest}:${{TOOLS:-/usr/bin}}:$PATH"', True),
            ("sh", "export PATH=" + shlex.quote(f"${{TOOLS:-/usr/bin}}:{self.dest}") + ":$PATH", True),
        ]:
            with self.subTest(statement=statement):
                profile = self.home / (".profile" if shell == "sh" else ".config/fish/config.fish")
                profile.parent.mkdir(parents=True, exist_ok=True)
                profile.write_text(statement + "\n", encoding="utf-8")
                for run in (1, 2):
                    p = self.install(modify=True, overrides={"SHELL": "/bin/" + shell})
                    self.assertEqual(p.returncode, 0, p.stderr)
                    self.assertEqual(f"Added {self.dest} to PATH" in p.stdout, not already and run == 1)
                    self.assertEqual(profile.read_text(encoding="utf-8").splitlines()[0], statement)
                    self.assertFalse((self.home / "unexpected").exists())

    def test_profile_matches_quoted_special_install_paths(self):
        def fish_quote(path):
            return "'" + str(path).replace("\\", "\\\\").replace("'", "\\'") + "'"

        plain_root = tempfile.TemporaryDirectory(prefix="pulp-profile-", dir=self.home.parent)
        self.addCleanup(plain_root.cleanup)
        plain_dir = Path(plain_root.name) / "bin"
        cases = [
            ("sh", self.home / "Pulp's bin", lambda path: f'export PATH="{path}":$PATH'),
            ("sh", self.home / "Pulp #1 bin", lambda path: f'export PATH="{path}":$PATH'),
            ("fish", self.home / "Pulp's bin", lambda path: f"set -gx PATH {fish_quote(path)} $PATH"),
            ("fish", self.home / "Pulp #1 bin", lambda path: f"set -gx PATH {fish_quote(path)} $PATH"),
            ("fish", self.home / "Pulp's #1 bin", lambda path: f"set -gx PATH {fish_quote(path)} $PATH"),
            ("fish", plain_dir, lambda path: f"set -gx PATH {path} $PATH"),
        ]
        for shell, install_dir, make_statement in cases:
            with self.subTest(shell=shell, install_dir=str(install_dir)):
                profile = self.home / (".profile" if shell == "sh" else ".config/fish/config.fish")
                profile.parent.mkdir(parents=True, exist_ok=True)
                statement = make_statement(install_dir)
                profile.write_text(statement + "\n", encoding="utf-8")
                for run in (1, 2):
                    p = self.install(modify=True, overrides={"SHELL": "/bin/" + shell,
                                                             "PULP_INSTALL_DIR": str(install_dir)})
                    self.assertEqual(p.returncode, 0, p.stderr)
                    self.assertNotIn(f"Added {install_dir} to PATH", p.stdout)
                    self.assertEqual(profile.read_text(encoding="utf-8").splitlines()[0], statement)

    def test_printed_install_directory_is_used(self):
        other = self.home / "user's #1 tools"
        p = self.install(args=("--version", VERSION, "--dir", str(other), "--no-modify-path"))
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(self.identities(), self.before)
        self.assertTrue((other / "pulp").is_file())
        line = next(line for line in p.stdout.splitlines() if " doctor " in line)
        self.assertEqual(shlex.split(line, comments=True), [str(other / "pulp"), "doctor"])
        again = self.install(args=("--dir", str(other), "--version", VERSION))
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertEqual(self.identities(), self.before)
        fish = self.install(args=("--dir=" + str(other),), overrides={"SHELL": "/usr/bin/fish"})
        self.assertEqual(fish.returncode, 0, fish.stderr)
        quoted = "'" + str(other / "pulp").replace("'", "\\'") + "'"
        self.assertIn(f"  {quoted} doctor ", fish.stdout)
        self.assertIn("set -gx PATH ", fish.stdout)
        self.assertNotIn("export PATH=", fish.stdout)

    def test_option_values_are_not_flags_and_explicit_dir_dot_uses_cwd(self):
        for args in (("--dir",), ("--version",),
                     ("--dir", "--no-modify-path"),
                     ("--version", "--no-modify-path"), ("--version=",), ("--dir=",),
                     ("--dir", ""), ("--version", ""), ("--version=--no-modify-path",)):
            with self.subTest(args=args):
                p = self.install(args=args)
                self.assertEqual(p.returncode, 2, p.stdout)
                self.assertIn("needs a value", p.stderr)
                self.assertEqual(self.identities(), self.before)

        for arg in ("--dir=bad\npath", "--dir=bad:path", "--directory=unintended"):
            with self.subTest(arg=arg):
                p = self.install(args=(arg,))
                self.assertEqual(p.returncode, 2, p.stdout)
                self.assertEqual(self.identities(), self.before)
                self.assertFalse((self.home / arg.split("=", 1)[1]).exists())

        p = self.install(args=("--dir=.", "--no-modify-path"))
        self.assertEqual(p.returncode, 0, p.stderr)
        for name in TOOLS:
            self.assertTrue((self.home / name).is_file())
            (self.home / name).unlink()

    def test_current(self):
        p = self.install()
        self.assertEqual(p.returncode, 0, p.stderr)
        for name in TOOLS:
            self.assertEqual((self.dest / name).read_bytes(), (self.payload / name).read_bytes())
        self.assertNotIn("CLI + matching SDK", p.stdout)
        self.assertNotIn("sdk install", (self.home / "requests").read_text(encoding="utf-8"))
        commands = [shlex.split(line, comments=True) for line in p.stdout.splitlines()
                    if line.startswith("  ") and " upgrade " in line]
        self.assertEqual(commands, [[str(self.dest / "pulp"), "upgrade", flag]
                                    for flag in ("--check-only", "--install")])

    def test_refuse_before_replacing(self):
        for tool in TOOLS:
            path = self.payload / tool
            text = path.read_text(encoding="utf-8")
            for issue in ("missing", "empty", "not-executable", "mismatch", "failed", "link"):
                with self.subTest(tool=tool, issue=issue):
                    path.unlink()
                    if issue == "link":
                        self.executable(self.home / tool, text)
                        path.symlink_to(self.home / tool)
                    elif issue == "empty":
                        self.executable(path, "")
                    elif issue == "not-executable":
                        path.write_text(text, encoding="utf-8")
                    elif issue == "mismatch":
                        self.executable(path, text.replace(VERSION, "1.309.0"))
                    elif issue == "failed":
                        self.executable(path, text + "exit 1\n")
                    p = self.install(version=VERSION)
                    path.unlink(missing_ok=True)
                    self.executable(path, text)
                    self.assertNotEqual(p.returncode, 0, p.stdout)
                    self.assertIn(tool, p.stderr)
                    self.assertEqual(self.before, self.identities())
                    self.assertNotIn("installed successfully", p.stdout)

    def test_empty_directory_argument_preserves_the_working_directory(self):
        project = self.home / "pulp"
        project.write_text("project file", encoding="utf-8")
        p = self.install(args=("--dir=",))
        self.assertEqual(p.returncode, 2, p.stdout)
        self.assertIn("--dir=.", p.stderr)
        self.assertEqual(project.read_text(encoding="utf-8"), "project file")
        self.assertEqual(self.identities(), self.before)

    def test_version_pin_works_in_either_order(self):
        for args in (("--no-modify-path", "--version", VERSION), ("--version", VERSION, "--no-modify-path")):
            good = self.install(version="1.310.1", args=args)
            self.assertEqual(good.returncode, 0, good.stderr)
            before = self.identities()
            rejected = self.install(args=[a if a != VERSION else "1.310.1" for a in args])
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("Expected pulp 1.310.1", rejected.stderr)
            self.assertEqual(self.identities(), before)

    def test_preflight_refuses_unsafe_destinations(self):
        last = self.dest / "pulp-mcp"
        last.unlink()
        last.mkdir()
        (last / "user-data").write_bytes(b"keep")
        for kind in ("directory", "symlink"):
            with self.subTest(kind=kind):
                if kind == "symlink":
                    last.rename(self.home / "outside")
                    last.symlink_to(self.home / "outside" / "user-data")
                p = self.install()
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertIn("pulp-mcp", p.stderr)
                for name, prior in zip(TOOLS[:2], self.before[:2]):
                    self.assertEqual((self.dest / name).stat().st_ino, prior[0])
                self.assertEqual((last if last.is_symlink() else last / "user-data").read_bytes(), b"keep")
                self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))

    def fault_at_move(self, tool, fault="fail"):
        # Let the real rename finish before sending TERM. The shell may
        # receive it before it executes its next statement.
        self.executable(self.traps / "mv", r"""#!/bin/sh
[ "$1" != -f ] || shift
crash() {
    [ "$(cat "$PULP_INSTALL_DIR/.pulp-install/pid")" = "pulp-v1 $PPID" ] || exit 75
    /bin/mv "$@" || exit 72
    kill -KILL "$PPID"
    exit 0
}
case "$1" in
    */done) [ "$FAULT" != committed ] || crash "$@" ;;
    */new/*)
        echo "$2" >> "$HOME/moves"
        if [ "$2" = "$PULP_INSTALL_DIR/$TOOL" ]; then
            [ "$FAULT" != crash ] || crash "$@"
            [ "$FAULT" != committed ] || exec /bin/mv "$@"
            if [ "$FAULT" = foreign ]; then
                for other in pulp pulp-cpp; do
                    echo other > "$HOME/other"
                    /bin/mv -f "$HOME/other" "$PULP_INSTALL_DIR/$other"
                done
            fi
            if [ "$FAULT" = interrupt ]; then
                /bin/mv "$@" || exit 72
                kill -TERM "$PPID"
                exit 0
            fi
            exit 73
        fi ;;
    "$PULP_INSTALL_DIR/pulp") [ "$FAULT" != recovery ] || exit 74 ;;
esac
exec /bin/mv "$@"
""")
        moves = self.home / "moves"
        moves.unlink(missing_ok=True)
        p = self.install(overrides=dict(TOOL=tool, FAULT=fault))
        self.assertNotEqual(p.returncode, 0, p.stdout)
        self.assertNotIn("installed successfully", p.stdout)
        self.assertTrue(moves.is_file(), p.stderr)
        attempts = moves.read_text(encoding="utf-8").splitlines()
        self.assertIn(str(self.dest / "pulp"), attempts)
        self.assertEqual(attempts[-1], str(self.dest / tool))
        return p

    def test_racing_restore_preserves_both_versions(self):
        self.executable(self.traps / "stat", r"""#!/bin/sh
/usr/bin/stat "$@" || exit 1
case "$3" in
    "$PULP_INSTALL_DIR/pulp"|*/undo/pulp)
        echo newer > "$HOME/other"
        /bin/mv -f "$HOME/other" "$PULP_INSTALL_DIR/pulp" ;;
esac
""")
        p = self.fault_at_move("pulp-mcp")
        self.assertEqual((self.dest / "pulp").read_bytes(), b"newer\n")
        self.assertIn(str(self.stage / "undo"), p.stderr)
        self.assertEqual((self.stage / "undo/pulp").read_bytes(), (self.payload / "pulp").read_bytes())
        self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])

    def test_restore_does_not_link_inside_a_new_directory(self):
        # Occupy the name at the instant of the final link operation.
        for command in ("ln", "link"):
            self.executable(self.traps / command, r"""#!/bin/sh
case "$1" in */.pulp-install/old/pulp) mkdir "$2" || exit 79 ;; esac
PATH=/usr/bin:/bin
exec "${0##*/}" "$@"
""")
        p = self.fault_at_move("pulp-mcp")
        destination = self.dest / "pulp"
        self.assertTrue(destination.is_dir(), p.stderr)
        self.assertEqual(list(destination.iterdir()), [])
        self.assertIn(str(self.stage / "undo"), p.stderr)
        self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])
        self.assertEqual((self.stage / "undo/pulp").read_bytes(), (self.payload / "pulp").read_bytes())

    def test_flushes_before_swap_and_before_cleanup(self):
        self.executable(self.traps / "sync", r"""#!/bin/sh
cd "$PULP_INSTALL_DIR/.pulp-install" || exit 3
test -s files && test -f old/pulp || exit 4
if test -f new/pulp; then test old/pulp -ef ../pulp || exit 5; echo before >> "$HOME/order"; fi
cat state >> "$HOME/order"
""")
        p = self.install()
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertTrue((self.home / "order").is_file(), "no sync before releasing the backups")
        self.assertEqual((self.home / "order").read_bytes(), b"before\nswapping\ncommitted\n")

    def test_rollback_leaves_a_concurrent_writers_files(self):
        (self.dest / "pulp-cpp").unlink()
        p = self.fault_at_move("pulp-mcp", "foreign")
        self.assertIn("Leaving changed file", p.stderr)
        for tool in TOOLS[:2]:
            self.assertEqual((self.dest / tool).read_bytes(), b"other\n")
        self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])

    def test_killed_mid_swap_requires_manual_recovery(self):
        (self.dest / "pulp-cpp").unlink()
        self.assertEqual(self.fault_at_move("pulp-cpp", "crash").returncode, -9)
        self.assertTrue((self.stage / "state").is_file())
        self.assertEqual((self.stage / "state").read_text(encoding="utf-8").strip(), "swapping")
        entries = (self.stage / "files").read_text(encoding="utf-8").splitlines()
        self.assertEqual([(e[0], e.split(" ", 1)[1]) for e in entries], list(zip("RAR", TOOLS)))
        before = self.identities()
        retry = self.install()
        self.assertNotEqual(retry.returncode, 0)
        self.assertIn("restore R", retry.stderr)
        self.assertIn("delete A", retry.stderr)
        self.assertIn("move .pulp-install aside", retry.stderr.splitlines()[-1])
        doc = INSTALLER.parents[2] / "docs/reference/cli.md"
        self.assertIn("move `.pulp-install` aside", doc.read_text(encoding="utf-8"))
        self.assertEqual(self.identities(), before)
        self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])

    def test_killed_before_swap_allows_retry(self):
        for command, argument, delegate in (("mkdir", str(self.stage / "old"), '/bin/mkdir "$1"'),
                                            ("sort", "-r", '/usr/bin/sort "$@"')):
            with self.subTest(command=command):
                shim = self.traps / command
                self.executable(shim, f'''#!/bin/sh
if [ "$1" = {shlex.quote(argument)} ]; then
    {delegate} || exit 72
    kill -KILL "$PPID"
    exit 0
fi
PATH=/usr/bin:/bin
exec {command} "$@"
''')
                before = self.identities()
                killed = self.install()
                shim.unlink()
                self.assertEqual(killed.returncode, -9, killed.stderr)
                self.assertTrue((self.stage / "old").is_dir())
                self.assertFalse((self.stage / "state").exists())
                self.assertEqual(self.identities(), before)
                retried = self.install()
                if self.stage.exists():
                    self.stage.rename(self.home / f"saved-{command}")
                self.assertEqual(retried.returncode, 0, retried.stderr)
                self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))

    def test_originals_survive_incomplete_recovery_records(self):
        self.fault_at_move("pulp-cpp", "crash")
        state = self.stage / "state"
        before = self.identities()
        state.unlink()
        for content in (None, b"", b"unknown", b"committed"):
            if content is not None:
                state.write_bytes(content)
            if content == b"committed":
                (self.stage / "files").unlink()
            p = self.install()
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(str(self.stage), p.stderr)
            self.assertEqual(self.identities(), before)
            self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])

    def test_missing_state_after_directory_creation_requires_recovery(self):
        (self.payload / "runtime").mkdir()
        self.executable(self.traps / "mkdir", r'''#!/bin/sh
/bin/mkdir "$@" || exit 72
if [ "$1" = "$PULP_INSTALL_DIR/runtime" ]; then kill -KILL "$PPID"; fi
''')
        self.assertEqual(self.install().returncode, -9)
        (self.stage / "state").unlink()
        p = self.install()
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("Interrupted installation", p.stderr)
        self.assertTrue((self.dest / "runtime").is_dir())
        self.assertEqual(self.identities(), self.before)

    def test_orphaned_cleanup_gives_a_safe_retry(self):
        self.fault_at_move("pulp-mcp", "committed")
        marker = self.stage / "retiring"
        marker.mkdir()
        p = self.install()
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("Saved files remain", p.stderr)
        self.assertEqual(shlex.split(p.stderr.splitlines()[-1]), ["rmdir", str(marker)])
        self.assertEqual((self.stage / "old/pulp").read_bytes(), self.before[0][2])
        marker.rmdir()
        self.assertEqual(self.install().returncode, 0)

    def test_retry_must_flush_before_removing_backups(self):
        self.assertEqual(self.fault_at_move("pulp-mcp", "committed").returncode, -9)
        prior = self.identities()
        owner = (self.stage / "pid").read_bytes()
        self.executable(self.traps / "sync", r"""#!/bin/sh
cat "$PULP_INSTALL_DIR/.pulp-install/state" >> "$HOME/retry-states"
exit 75
""")
        refused = self.install()
        self.assertNotEqual(refused.returncode, 0)
        self.assertEqual((self.home / "retry-states").read_bytes(), b"committed\n")
        self.assertIn("Cannot flush the previous installation", refused.stderr)
        self.assertEqual((self.stage / "pid").read_bytes(), owner)
        self.assertFalse((self.stage / "retiring").exists())
        self.assertEqual(self.identities(), prior)
        for name, original in zip(TOOLS, self.before):
            self.assertEqual((self.stage / "old" / name).read_bytes(), original[2])
        self.executable(self.traps / "sync", "#!/bin/sh\nexit 0\n")
        self.assertEqual(self.install().returncode, 0)

    def test_killed_after_commit_allows_retry(self):
        self.assertEqual(self.fault_at_move("pulp-mcp", "committed").returncode, -9)
        self.assertEqual((self.stage / "state").read_text(encoding="utf-8").strip(), "committed")
        self.assertEqual(self.install().returncode, 0)
        self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))

    def test_retry_requires_verified_inactive_writer(self):
        self.stage.mkdir()
        for owner in (None, f"pulp-v1 {os.getpid()}"):
            if owner:
                (self.stage / "pid").write_text(owner, encoding="utf-8")
            p = self.install()
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("is running" if owner else "Cannot verify ownership", p.stderr)
            self.assertTrue(self.stage.is_dir())
            self.assertEqual(self.identities(), self.before)
        (self.stage / "pid").write_text("pulp-v1 99999999", encoding="utf-8")
        self.assertEqual(self.install().returncode, 0)
        self.assertFalse(self.stage.exists())

    def test_restore_after_a_late_failure_or_interrupt(self):
        (self.dest / "pulp").chmod(0o751)
        (self.dest / "pulp-cpp").chmod(0o555)
        (self.dest / "pulp-mcp").chmod(0o700)
        prior = self.identities()
        for tool in TOOLS[1:]:
            for fault in ("fail", "interrupt"):
                with self.subTest(tool=tool, fault=fault):
                    self.fault_at_move(tool, fault)
                    self.assertEqual(self.identities(), prior)
                    self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))

    def test_restore_partial_and_fresh_installations(self):
        (self.dest / "pulp").unlink()
        for fresh in (False, True):
            if fresh:
                for name in TOOLS[1:]:
                    (self.dest / name).unlink()
            prior = self.identities()
            self.fault_at_move("pulp-mcp", "interrupt")
            self.assertEqual(self.identities(), prior)
            self.assertEqual(sorted(f.name for f in self.dest.iterdir()), [] if fresh else list(TOOLS[1:]))

    def test_restore_other_payloads_without_removing_user_files(self):
        old = self.dest / "browser_capture"
        old.mkdir()
        (old / "user").write_bytes(b"keep")
        (old / "capture.mjs").write_bytes(b"old")
        for folder in ("browser_capture", "jsx-runtime"):
            (self.payload / folder).mkdir()
            (self.payload / folder / "capture.mjs").write_bytes(b"new")
        p = self.fault_at_move("pulp-mcp")
        self.assertEqual(self.identities(), self.before, p.stderr)
        self.assertEqual((old / "capture.mjs").read_bytes(), b"old")
        self.assertEqual((old / "user").read_bytes(), b"keep")
        self.assertEqual(sorted(f.name for f in self.dest.iterdir()), ["browser_capture", *TOOLS])
        (self.traps / "mv").unlink()
        good = self.install()
        self.assertEqual(good.returncode, 0, good.stderr)
        self.assertEqual((old / "user").read_bytes(), b"keep")
        self.assertEqual((old / "capture.mjs").read_bytes(), b"new")
        self.assertEqual((self.dest / "jsx-runtime" / "capture.mjs").read_bytes(), b"new")

    def test_report_preserved_copy_if_restoring_fails(self):
        p = self.fault_at_move("pulp-mcp", "recovery")
        backup = self.stage / "old"
        self.assertIn(str(backup), p.stderr)
        self.assertEqual(self.identities()[1:], self.before[1:])
        self.assertEqual((backup / "pulp").read_bytes(), self.before[0][2])
        (self.traps / "mv").unlink()
        retry = self.install()
        self.assertNotEqual(retry.returncode, 0)
        self.assertEqual((backup / "pulp").read_bytes(), self.before[0][2])

    def test_complete_archive_for_a_different_release(self):
        p = self.install(version="1.310.1")
        self.assertNotEqual(p.returncode, 0, p.stdout)
        self.assertIn(f"Expected pulp 1.310.1, received {VERSION}", p.stderr)
        self.assertEqual(self.identities(), self.before)
        self.assertNotIn("installed successfully", p.stdout)

    def test_prerelease_pin_must_match_exactly(self):
        version = "1.320.0-rc1"
        for name, source in zip(TOOLS, (LAUNCHER, CPP, SERVER)):
            self.executable(self.payload / name, source.replace(VERSION, version))
        good = self.install(version=version)
        self.assertEqual(good.returncode, 0, good.stderr)
        before = self.identities()
        bad = self.install(version="1.320.0-rc2")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn(f"Expected pulp 1.320.0-rc2, received {version}", bad.stderr)
        self.assertEqual(self.identities(), before)

    def test_bad_pin_cannot_select_a_legacy_layout(self):
        for tool in TOOLS[1:]:
            (self.payload / tool).unlink()
        for pin in ("0.77.0\ninvalid", "invalid\n0.77.0"):
            with self.subTest(pin=pin):
                p = self.install(version=pin)
                self.assertNotEqual(p.returncode, 0, p.stdout)
                self.assertIn("Invalid Pulp release tag", p.stderr)
                self.assertEqual(self.identities(), self.before)

    def test_report_a_bounded_loader_error(self):
        self.executable(self.payload / "pulp-cpp", r"""#!/bin/sh
printf 'missing libfixture.so\n\033[31m%01800d' 0 >&2
exit 127
""")
        p = self.install()
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("Cannot run pulp-cpp version", p.stderr)
        self.assertIn("missing libfixture.so", p.stderr)
        self.assertNotIn("\033", p.stderr)
        self.assertLess(len(p.stderr), 1024)
        self.assertEqual(self.identities(), self.before)

    def test_probe_uses_the_incoming_tools(self):
        overrides = dict(PULP_USE_CPP="1", PULP_RS_CPP_BINARY=str(self.dest / "pulp-cpp"),
                         PULP_RS_CLI_VERSION="1.309.0", PULP_UPGRADE_INSTALL_TARBALL_DIR=str(self.dest))
        for name in TOOLS:
            tool = self.payload / name
            checks = "".join(f'test -z "${{{key}:-}}" || exit 23\n' for key in overrides)
            self.executable(tool, tool.read_text(encoding="utf-8").replace("#!/bin/sh\n", "#!/bin/sh\n" + checks))
        p = self.install(version=VERSION, overrides=overrides)
        self.assertEqual(p.returncode, 0, p.stderr)
        for name in TOOLS:
            self.assertEqual((self.dest / name).read_bytes(), (self.payload / name).read_bytes())

    def test_probes_do_not_execute_in_tmpdir(self):
        noexec = self.home / "noexec"
        noexec.mkdir()
        check = 'case "$PWD/" in "$TMPDIR/"*) echo "Permission denied" >&2; exit 126 ;; esac\n'
        for name, source in zip(TOOLS, (LAUNCHER, CPP, SERVER)):
            self.executable(self.payload / name, source.replace("#!/bin/sh\n", "#!/bin/sh\n" + check))
        p = self.install(overrides={"TMPDIR": str(noexec)})
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))
        self.executable(self.payload / "pulp-cpp", "#!/bin/sh\nexit 127\n")
        before = self.identities()
        bad = self.install(overrides={"TMPDIR": str(noexec)})
        self.assertNotEqual(bad.returncode, 0)
        self.assertEqual(self.identities(), before)
        self.assertEqual(sorted(f.name for f in self.dest.iterdir()), list(TOOLS))
        self.assertEqual(list(noexec.iterdir()), [])

    def test_no_launcher_to_fall_back_to(self):
        (self.payload / "pulp-mcp").unlink()
        self.dest = self.home / "new install"
        p = self.install()
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("pulp-mcp", p.stderr)
        self.assertFalse((self.dest / "pulp").exists())

    def test_matching_sdk(self):
        broken = ("marker-only", "wrong-version", "no-marker", "empty-config", "only-comment",
                  "incomplete", "empty-targets", "no-targets", "package-version", "no-version-file")
        for state in ("ok", "old", "local", "failed", "bad-status", "suffix", *broken):
            with self.subTest(state=state):
                (self.home / "requests").unlink(missing_ok=True)
                sdk = self.home / ".pulp" / "sdk" / VERSION
                config = sdk / "lib/cmake/Pulp/PulpConfig.cmake"
                config.parent.mkdir(parents=True, exist_ok=True)
                marker = sdk / "version.txt"
                marker.write_text("1.309.0" if state == "wrong-version" else VERSION + "\n", encoding="utf-8")
                targets = config.with_name("PulpTargets.cmake")
                package = config.with_name("PulpConfigVersion.cmake")
                config.write_text('include("${CMAKE_CURRENT_LIST_DIR}/PulpTargets.cmake")\n', encoding="utf-8")
                targets.write_text("add_library(Pulp::platform STATIC IMPORTED)\n", encoding="utf-8")
                number = "1.309.0" if state == "package-version" else VERSION
                package.write_text(f'set(PACKAGE_VERSION "{number}")\n', encoding="utf-8")
                if state == "empty-config":
                    config.write_bytes(b"")
                if state == "only-comment":
                    config.write_text("# PulpTargets.cmake\n", encoding="utf-8")
                if state == "empty-targets":
                    targets.write_bytes(b"")
                if state in ("incomplete", "no-targets"):
                    targets.unlink()
                if state in ("incomplete", "no-version-file"):
                    package.unlink()
                if state == "marker-only":
                    config.unlink()
                if state == "no-marker":
                    marker.unlink()
                pin = self.home / "pulp.toml"
                pin.write_text('sdk_version = "1.309.0"\n', encoding="utf-8")
                prior = {f: f.read_bytes() for f in (config, marker, targets, package) if f.exists()}
                p = self.install(state)
                self.assertEqual(prior, {f: f.read_bytes() for f in (config, marker, targets, package) if f.exists()})
                self.assertEqual(pin.read_text(encoding="utf-8"), 'sdk_version = "1.309.0"\n')
                self.assertEqual(p.returncode, 0, p.stderr)
                calls = (self.home / "requests").read_text(encoding="utf-8").splitlines()
                partial = state in broken
                self.assertEqual(calls.count(f"sdk install --version {VERSION}"), int(not partial))
                self.assertEqual(calls.count("sdk status"), int(state != "failed" and not partial))
                if partial:
                    self.assertIn(str(sdk), p.stdout)
                    self.assertIn("Move only", p.stdout)
                    self.assertNotIn("sdk clean", p.stdout)
                self.assertEqual("CLI + matching SDK" in p.stdout, state == "ok")
                if state != "ok":
                    command = next(line.removeprefix("Retry with: ") for line in p.stdout.splitlines()
                                   if line.startswith("Retry with: "))
                    self.assertEqual(shlex.split(command),
                                     [str(self.dest / "pulp"), "sdk", "install", "--version", VERSION])

    def test_empty_sdk_cache_allows_install(self):
        sdk = self.home / ".pulp" / "sdk" / VERSION
        sdk.mkdir(parents=True)
        p = self.install(state="failed")
        self.assertEqual(p.returncode, 0, p.stderr)
        requests = self.home / "requests"
        self.assertIn(f"sdk install --version {VERSION}", requests.read_text(encoding="utf-8"))
        self.assertNotIn("Move only this version directory", p.stdout)
        hidden = sdk / ".keep"
        hidden.write_bytes(b"user data")
        requests.unlink()
        p = self.install(state="failed")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertNotIn("sdk install", requests.read_text(encoding="utf-8"))
        self.assertIn("Move only this version directory", p.stdout)
        self.assertEqual(hidden.read_bytes(), b"user data")

    def test_single_tool_pin(self):
        (self.payload / "pulp-mcp").unlink()
        (self.payload / "pulp-cpp").unlink()
        self.executable(self.payload / "pulp", "#!/bin/sh\nexit 1\n")
        p = self.install(version="0.77.0")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertNotIn("CLI + matching SDK", p.stdout)
        self.assertNotIn("PULP_MCP_BINARY", p.stdout)
        self.assertEqual(self.identities()[1:], self.before[1:])

    def test_dual_tool_pins(self):
        (self.payload / "pulp-mcp").unlink()
        self.executable(self.payload / "pulp", "#!/bin/sh\nexit 1\n")
        for version in ("0.78.0", "0.101.0"):
            with self.subTest(version=version):
                self.executable(self.payload / "pulp-cpp", CPP.replace(VERSION, version))
                p = self.install(version=version, modify=version == "0.78.0")
                self.assertEqual(p.returncode, 0, p.stderr)
                self.assertNotIn("PULP_MCP_BINARY", p.stdout)
                self.assertEqual(self.identities()[2], self.before[2])
                self.assertEqual((self.dest / "pulp-cpp").read_text(encoding="utf-8"), CPP.replace(VERSION, version))
                for profile in self.home.glob(".*profile"):
                    self.assertNotIn("PULP_MCP_BINARY", profile.read_text(encoding="utf-8"))

    def test_extra_companions_still_need_to_match(self):
        for version, extra in (("0.77.0", "pulp-cpp"), ("0.77.0", "pulp-mcp"), ("0.101.0", "pulp-mcp")):
            with self.subTest(version=version, extra=extra):
                for name, text in (("pulp-cpp", CPP), ("pulp-mcp", SERVER)):
                    self.executable(self.payload / name, text.replace(VERSION, version))
                good = self.install(version=version)
                self.assertEqual(good.returncode, 0, good.stderr)
                self.assertIn("PULP_MCP_BINARY", good.stdout)
                before = self.identities()
                self.executable(self.payload / extra, CPP if extra == "pulp-cpp" else SERVER)
                bad = self.install(version=version)
                self.assertNotEqual(bad.returncode, 0, bad.stdout)
                self.assertIn(extra, bad.stderr)
                self.assertEqual(self.identities(), before)

    def test_required_companions(self):
        (self.payload / "pulp-mcp").unlink()
        for version in ("0.78.0", "0.101.0", "0.102.0"):
            for issue in ("missing", "other-version") if version != "0.102.0" else ("missing",):
                with self.subTest(version=version, issue=issue):
                    cpp = self.payload / "pulp-cpp"
                    cpp.unlink(missing_ok=True)
                    if version == "0.102.0":
                        self.executable(cpp, CPP.replace(VERSION, version))
                    elif issue == "other-version":
                        self.executable(cpp, CPP)
                    before = self.identities()
                    p = self.install(version=version)
                    self.assertNotEqual(p.returncode, 0, p.stdout)
                    self.assertIn("pulp-mcp" if version == "0.102.0" else "pulp-cpp", p.stderr)
                    self.assertEqual(self.identities(), before)


if __name__ == "__main__":
    unittest.main()
