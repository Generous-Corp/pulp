#!/usr/bin/env python3
"""pick_yaml_python.sh prefers an interpreter that imports yaml and never fails."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "pick_yaml_python.sh"


def fake(directory: Path, name: str, has_yaml: bool, old: bool = False, has_jsonschema: bool = True) -> str:
    """A shell stand-in for python: it fails the way the real one would for the
    command text it is given (no yaml module; a version check against 3.11)."""
    path = directory / name
    lines = ["#!/bin/sh", 'code="$2"']
    if not has_yaml:
        lines.append('case "$code" in *yaml*) exit 1;; esac')
    if not has_jsonschema:
        lines.append('case "$code" in *jsonschema*) exit 1;; esac')
    if old:
        lines.append('case "$code" in *"(3, 11)"*) exit 1;; esac')
    lines.append("exit 0")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    path.chmod(0o755)
    return str(path)


def pick(candidates: list[str], **extra: str) -> tuple[str, str]:
    env = dict(os.environ)
    env.pop("PYTHON", None)
    env.update(
        PULP_PYTHON_CANDIDATES=" ".join(candidates),
        PULP_GATES_PYTHON_VENV="/nonexistent/pulp-gates-python",
    )
    env.update(extra)
    done = subprocess.run(
        ["/bin/bash", "-c", f'source "{SCRIPT}"; pulp_pick_yaml_python'],
        capture_output=True, text=True, encoding="utf-8", env=env, check=True,
    )
    return done.stdout.strip(), done.stderr


class PickYamlPython(unittest.TestCase):
    def test_a_yaml_less_interpreter_listed_first_is_skipped(self):
        with tempfile.TemporaryDirectory() as tmp:
            bare = fake(Path(tmp), "bare", False)
            good = fake(Path(tmp), "good", True)
            self.assertEqual(pick([bare, good])[0], good)

    def test_an_interpreter_below_python_3_11_is_skipped_even_with_yaml(self):
        with tempfile.TemporaryDirectory() as tmp:
            old = fake(Path(tmp), "old", True, old=True)
            good = fake(Path(tmp), "good", True)
            self.assertEqual(pick([old, good])[0], good)

    def test_the_first_interpreter_is_kept_when_it_has_yaml(self):
        with tempfile.TemporaryDirectory() as tmp:
            one = fake(Path(tmp), "one", True)
            two = fake(Path(tmp), "two", True)
            self.assertEqual(pick([one, two])[0], one)

    def test_no_interpreter_with_yaml_falls_back_to_the_first_usable_one(self):
        with tempfile.TemporaryDirectory() as tmp:
            bare = fake(Path(tmp), "bare", False)
            other = fake(Path(tmp), "other", False)
            self.assertEqual(pick([str(Path(tmp) / "missing"), bare, other])[0], bare)

    def test_nothing_usable_prints_python3(self):
        self.assertEqual(pick(["/nonexistent/python3"])[0], "python3")

    def test_venv_is_preferred_when_it_has_the_declared_dependencies(self):
        with tempfile.TemporaryDirectory() as tmp:
            venv = Path(tmp) / "venv"
            (venv / "bin").mkdir(parents=True)
            chosen = fake(venv, "bin/python3", True)
            other = fake(Path(tmp), "other", True)
            self.assertEqual(pick([other], PULP_GATES_PYTHON_VENV=str(venv))[0], chosen)

    def test_candidate_with_only_yaml_is_skipped_for_another_declared_module(self):
        with tempfile.TemporaryDirectory() as tmp:
            yaml_only = fake(Path(tmp), "yaml-only", True, has_jsonschema=False)
            good = fake(Path(tmp), "good", True, has_jsonschema=True)
            manifest = Path(tmp) / "requirements.txt"
            manifest.write_text("PyYAML==6.0.5\njsonschema==4.0\n", encoding="utf-8")
            self.assertEqual(pick([yaml_only, good], PULP_GATE_PYTHON_REQUIREMENTS=str(manifest))[0], good)

    def test_deficient_preset_is_overridden_with_a_warning(self):
        with tempfile.TemporaryDirectory() as tmp:
            preset = fake(Path(tmp), "preset", False)
            good = fake(Path(tmp), "good", True)
            chosen, warning = pick([good], PYTHON=preset)
            self.assertEqual(chosen, good)
            self.assertIn("PYTHON=", warning)

    def test_bootstrap_installs_only_through_the_new_venv(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            base = root / "base"
            target = root / "venv"
            log = root / "pip.log"
            base.write_text(
                "#!/bin/sh\n"
                "if [ \"$1\" = \"-m\" ] && [ \"$2\" = \"venv\" ]; then\n"
                f"  mkdir -p \"$3/bin\"; cp \"$0\" \"$3/bin/python3\"; exit 0;\nfi\n"
                f"if [ \"$1\" = \"-m\" ] && [ \"$2\" = \"pip\" ]; then echo \"$0\" >> {log!s}; exit 1; fi\nexit 0\n", encoding="utf-8")
            base.chmod(0o755)
            manifest = root / "requirements.txt"
            manifest.write_text("PyYAML==6.0.5\n", encoding="utf-8")
            proc = subprocess.run(
                ["/bin/bash", "-c", f'source "{SCRIPT}"; pulp_bootstrap_gate_python'],
                capture_output=True, text=True, encoding="utf-8", check=False,
                env=dict(os.environ, PYTHON="", PULP_PYTHON_CANDIDATES=str(base),
                          PULP_GATES_PYTHON_VENV=str(target),
                          PULP_GATE_PYTHON_REQUIREMENTS=str(manifest)),
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertEqual(log.read_text(encoding="utf-8").strip(), str(target / "bin/python3"))

    def test_bootstrap_uses_the_only_modern_interpreter_from_python(self):
        for entrypoint in ("helper", "gates"):
            for command_name in (False, True):
                with self.subTest(entrypoint=entrypoint, command_name=command_name):
                    with tempfile.TemporaryDirectory(prefix="gate python ") as tmp:
                        root = Path(tmp)
                        base = root / "configured-python"
                        target = root / "venv"
                        log = root / "calls.log"
                        base.write_text(
                            '#!/bin/sh\n'
                            'printf "%s\\t%s\\n" "$0" "$*" >> "$BOOTSTRAP_LOG"\n'
                            'case "$1" in\n'
                            '  -c) case "$2" in *"import yaml"*) test -f "$0.ready"; exit $?;; esac; exit 0;;\n'
                            '  -m) case "$2" in\n'
                            '    venv) mkdir -p "$3/bin"; cp "$0" "$3/bin/python3"; exit $?;;\n'
                            '    pip) touch "$0.ready"; exit $?;;\n'
                            '  esac;;\n'
                            '  *gate_python_deps_check.py) test -f "$0.ready"; exit $?;;\n'
                            '  *gates_preflight.py) exit 73;;\n'
                            'esac\nexit 1\n', encoding="utf-8",
                        )
                        base.chmod(0o755)
                        old = fake(root, "old", False, old=True)
                        manifest = root / "requirements.txt"
                        manifest.write_text("PyYAML==6.0.5\n", encoding="utf-8")
                        env = dict(
                            os.environ, PYTHON=base.name if command_name else str(base),
                            PATH=str(root) + os.pathsep + os.environ["PATH"],
                            PULP_PYTHON_CANDIDATES=old,
                            PULP_GATES_PYTHON_VENV=str(target),
                            PULP_GATE_PYTHON_REQUIREMENTS=str(manifest),
                            PULP_GATES_SKIP_PREFLIGHT="0", BOOTSTRAP_LOG=str(log),
                        )
                        if entrypoint == "helper":
                            command = ["/bin/bash", "-c", f'source "{SCRIPT}"; pulp_bootstrap_gate_python']
                            expected = 0
                        else:
                            # Run the actual entrypoint through its dependency probe. The
                            # stand-in stops at preflight before unrelated gates or fetches.
                            scripts = root / "tools" / "scripts"
                            scripts.mkdir(parents=True)
                            for name in ("gates.sh", "pick_yaml_python.sh", "gate_python_deps_check.py"):
                                shutil.copyfile(HERE / name, scripts / name)
                            (scripts / "gates_preflight.py").touch()
                            subprocess.run(["git", "init", "-q", str(root)], check=True, capture_output=True)
                            command = ["/bin/bash", str(scripts / "gates.sh"), "--bootstrap"]
                            expected = 73
                        proc = subprocess.run(command, cwd=root, env=env, capture_output=True, text=True, encoding="utf-8")
                        self.assertEqual(proc.returncode, expected, proc.stderr)
                        calls = log.read_text(encoding="utf-8").splitlines()
                        self.assertIn(f"{base}\t-m venv {target}", calls)
                        self.assertIn(f"{target}/bin/python3\t-m pip install -r {manifest}", calls)
                        self.assertTrue(Path(str(target / "bin/python3") + ".ready").exists())
                        if entrypoint == "gates":
                            self.assertTrue(any(c.startswith(f"{target}/bin/python3\t") and
                                                "gates_preflight.py" in c for c in calls))

    def test_gates_and_the_hook_use_it_only_when_python_is_unset(self):
        gates = (HERE / "gates.sh").read_text(encoding="utf-8")
        hook = (HERE.parents[1] / ".githooks" / "pre-push").read_text(encoding="utf-8")
        self.assertIn('[ -f "$ROOT/tools/scripts/pick_yaml_python.sh" ]', gates)
        self.assertIn("pulp_pick_yaml_python", gates)
        self.assertIn("pulp_pick_yaml_python", hook)

    def test_probe_names_a_missing_module(self):
        with tempfile.TemporaryDirectory() as tmp:
            manifest = Path(tmp) / "requirements.txt"
            manifest.write_text("module_that_does_not_exist==1\n", encoding="utf-8")
            probe = subprocess.run(
                [os.environ.get("PYTHON", "python3"), str(HERE / "gate_python_deps_check.py")],
                capture_output=True, text=True, encoding="utf-8",
                env=dict(os.environ, PULP_GATE_PYTHON_REQUIREMENTS=str(manifest)), check=False,
            )
            self.assertNotEqual(probe.returncode, 0)
            self.assertIn("module_that_does_not_exist", probe.stderr)


if __name__ == "__main__":
    unittest.main()
