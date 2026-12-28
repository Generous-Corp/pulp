#!/usr/bin/env python3
"""Exercise the optional Fusion branch of the combined installer."""

from __future__ import annotations

import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/scripts/build_combined_installer.sh"


def aax_functions() -> str:
    text = SCRIPT.read_text(encoding="utf-8")
    match = re.search(
        r"verify_presigned_aax\(\) \{.*?\n\nplugin_dir\(\)", text, re.DOTALL
    )
    if not match:
        raise AssertionError("could not locate the AAX verification functions")
    return match.group(0).removesuffix("\n\nplugin_dir()")


class CombinedInstallerAaxTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tempdir = tempfile.TemporaryDirectory()
        self.root = Path(self.tempdir.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.bundle = self.root / "Example.aaxplugin"
        self.bundle.mkdir()
        self.validator = self.root / "validator.py"
        self.validator.write_text("", encoding="utf-8")
        self._write_command("codesign", "exit 0\n")
        self.wraptool = self.root / "wraptool"
        self._write_command("wraptool", 'echo "wraptool invoked" >&2\nexit 1\n', path=self.wraptool)
        self._write_command(
            "xattr",
            """\
target=${@: -1}
printf '%s\n' "$*" >> "$XATTR_LOG"
find "$target" -name .xattr-marker -delete
""",
        )

    def tearDown(self) -> None:
        self.tempdir.cleanup()

    def _write_command(self, name: str, body: str, *, path: Path | None = None) -> Path:
        command = path or self.bin / name
        command.write_text(f"#!/bin/bash\nset -e\n{body}", encoding="utf-8")
        command.chmod(command.stat().st_mode | stat.S_IXUSR)
        return command

    def _run_verify(self, allow: bool) -> subprocess.CompletedProcess[str]:
        harness = f"""#!/bin/bash
set -euo pipefail
VALIDATOR={self.validator}
ALLOW_UNVERIFIED_AAX_WRAP={1 if allow else 0}
{aax_functions()}
verify_presigned_aax "$1"
"""
        return subprocess.run(
            ["bash", "-c", harness, "verify", str(self.bundle)],
            env={
                **os.environ,
                "PATH": f"{self.bin}:{self.wraptool.parent}:{os.environ['PATH']}",
                "PULP_AAX_WRAPTOOL": str(self.wraptool),
            },
            text=True,
            encoding="utf-8",
            capture_output=True,
            check=False,
        )

    def test_failed_wraptool_verify_is_hard_failure_by_default(self) -> None:
        result = self._run_verify(False)
        self.assertEqual(result.returncode, 2)
        self.assertIn("sign_aax.sh", result.stderr)

    def test_explicit_flag_does_not_run_wraptool(self) -> None:
        result = self._run_verify(True)
        self.assertEqual(result.returncode, 0)
        self.assertNotIn("wraptool invoked", result.stderr)
        self.assertIn("private test package", result.stderr)
        self.assertIn("--allow-unverified-aax-wrap", result.stderr)

    def test_xattrs_are_removed_from_source_and_staged_payload(self) -> None:
        source = self.bundle / ".xattr-marker"
        staged = self.root / "staged" / self.bundle.name
        staged.mkdir(parents=True)
        staged_marker = staged / ".xattr-marker"
        source.touch()
        staged_marker.touch()
        harness = f"""#!/bin/bash
set -euo pipefail
{aax_functions()}
clear_bundle_xattrs "$1"
clear_bundle_xattrs "$2"
"""
        log = self.root / "xattr.log"
        result = subprocess.run(
            ["bash", "-c", harness, "xattrs", str(self.bundle), str(staged)],
            env={**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}", "XATTR_LOG": str(log)},
            text=True,
            encoding="utf-8",
            capture_output=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(source.exists())
        self.assertFalse(staged_marker.exists())
        self.assertEqual(
            log.read_text(encoding="utf-8").splitlines(),
            ["-rc " + str(self.bundle), "-rc " + str(staged)],
        )

    def test_packaging_uses_cleanup_for_source_and_staged_payload(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('clear_bundle_xattrs "$p"', text)
        self.assertIn('clear_bundle_xattrs "$plugin_root"', text)


SIGN_SCRIPT = ROOT / "tools/scripts/sign_aax.sh"

# Accepts only the option names wraptool 6.0.1 has, so a misspelt option fails here and not on a release.
FAKE_WRAPTOOL = r"""#!/bin/bash
set -e
printf 'wraptool %s\n' "$*" >> "$CALLS"
op=$1; shift; in= out= number= company= signid=
while [[ $# -gt 0 ]]; do case "$1" in
  -V|--dsigharden) shift ;;
  -i|--in) in=$2; shift 2 ;;
  -o|--out) out=$2; shift 2 ;;
  -C|--customernumber) number=$2; shift 2 ;;
  -N|--customername) company=$2; shift 2 ;;
  -I|--signid) signid=$2; shift 2 ;;
  *) echo "unrecognised option $1" >&2; exit 1 ;;
esac; done
if [[ $op == verify ]]; then echo 'The binary was signed, but not wrapped.'; exit 0; fi
[[ $op == sign && -n $number && -n $company && -n $signid && -d $in && -n $out && $in != "$out" ]] || exit 1
[[ -z "${FAIL_SIGN:-}" ]] || { echo "refused number $number: no iLok"; exit 1; }
cp -R "$in" "$out"
if [[ "${BREAK_OUTPUT_MODE:-}" == 1 ]]; then chmod 600 "$out/Contents/Resources/license"; fi
"""


class SignAaxTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.input = self.root / "Input.aaxplugin"
        (self.input / "Contents/MacOS").mkdir(parents=True)
        (self.input / "Contents/Frameworks/Helper.framework").mkdir(parents=True)
        (self.input / "Contents/MacOS/plugin").touch()
        (self.input / "Contents/MacOS/lib.dylib").touch()
        (self.input / "Contents/Frameworks/Helper.framework/Helper").touch()
        (self.input / "Contents/Resources").mkdir()
        (self.input / "Contents/Resources/license").write_text("canonical", encoding="utf-8")
        for entry in [self.input, *self.input.rglob("*")]:
            entry.chmod(0o755 if entry.is_dir() or entry.name == "plugin" else 0o644)
        self.log = self.root / "calls.log"
        self._tool("codesign", 'printf "codesign %s\\n" "$*" >> "$CALLS"\n')
        self._tool("security", 'case "$1" in\n  find-identity) echo "  1) ABC \"Developer ID Application: Test\"";;\n  find-generic-password) echo "CUSTOMER-SECRET";;\nesac\n')
        self.wraptool = self.root / "wraptool"
        self.wraptool.write_text(FAKE_WRAPTOOL, encoding="utf-8")
        self.wraptool.chmod(self.wraptool.stat().st_mode | stat.S_IXUSR)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _tool(self, name: str, body: str) -> None:
        path = self.bin / name
        path.write_text(f"#!/bin/bash\nset -e\n{body}", encoding="utf-8")
        path.chmod(path.stat().st_mode | stat.S_IXUSR)

    def run_sign(self, *extra: str, output: Path | None = None, mask: int = -1) -> subprocess.CompletedProcess[str]:
        output = output or self.root / "Output.aaxplugin"
        return subprocess.run(
            [str(SIGN_SCRIPT), str(self.input), str(output), "--company", "Test Company", *extra],
            env={**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}",
                 "PULP_AAX_WRAPTOOL": str(self.wraptool), "CALLS": str(self.log)},
            stdin=subprocess.DEVNULL, text=True, encoding="utf-8", capture_output=True, check=False, umask=mask,
        )

    def test_success_signs_nested_code_then_outer_and_hides_number(self) -> None:
        result = self.run_sign()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "Output.aaxplugin").is_dir())
        output = result.stdout + result.stderr
        self.assertNotIn("CUSTOMER-SECRET", output)
        calls = self.log.read_text(encoding="utf-8").splitlines()
        sign_index = next(i for i, line in enumerate(calls) if "wraptool sign" in line)
        verify_index = next(i for i, line in enumerate(calls) if "wraptool verify" in line)
        self.assertLess(sign_index, verify_index)
        self.assertLess(calls.index(next(line for line in calls if "lib.dylib" in line)),
                        calls.index(next(line for line in calls if line.endswith("/Input.aaxplugin"))))

    def test_destination_claimed_during_verification_is_untouched(self) -> None:
        self._tool("codesign", 'if [[ $1 == --verify ]]; then mv "$WINNER" "$DEST"; fi\n')
        for populated in (False, True):
            with self.subTest(populated=populated):
                output = self.root / f"Output{populated}.aaxplugin"
                winner = self.root / "winner"
                winner.mkdir()
                inode = winner.stat().st_ino
                if populated:
                    (winner / "marker").write_text("first", encoding="utf-8")
                with mock.patch.dict(os.environ, {"WINNER": str(winner), "DEST": str(output)}):
                    result = self.run_sign(output=output)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("cannot publish AAX bundle", result.stderr)
                self.assertEqual(output.stat().st_ino, inode)
                self.assertEqual(list(output.iterdir()), [output / "marker"] if populated else [])
                if populated:
                    self.assertEqual((output / "marker").read_text(encoding="utf-8"), "first")

    def test_failed_traversal_discards_partial_results_before_signing(self) -> None:
        for kind in ("f", "d"):
            with self.subTest(kind=kind):
                output = self.root / f"Failed{kind}.aaxplugin"
                self.log.unlink(missing_ok=True)
                self._tool("find", f"""
if [[ $3 == {kind} ]]; then
    printf '%s\\0' "$1/partial"
    exit 42
fi
exec /usr/bin/find "$@"
""")
                result = self.run_sign(output=output)
                self.assertEqual(result.returncode, 42, result.stderr)
                self.assertFalse(self.log.exists(), "must check both lists before signing")
                self.assertFalse(output.exists())

    def test_nested_paths_with_newlines_are_single_arguments(self) -> None:
        contents = self.input / "Contents"
        library = contents / "MacOS/one\ntwo.dylib"
        framework = contents / "Frameworks/three\nfour.framework"
        library.touch()
        framework.mkdir()
        # Match the other fixtures even under a group-writable umask.
        library.chmod(0o644)
        framework.chmod(0o755)
        self._tool("codesign", r"""
printf '%s\0' "${!#}" >> "$CALLS"
# A signer that reads stdin must not consume the remaining paths.
if [[ ${!#} == *.dylib ]]; then cat >/dev/null; fi
""")
        result = self.run_sign()
        self.assertEqual(result.returncode, 0, result.stderr)
        paths = self.log.read_bytes().split(b"\0")
        for path in (library, framework):
            self.assertTrue(any(p.endswith(os.fsencode(path.relative_to(self.input))) for p in paths))

    def test_input_named_signed_has_distinct_vendor_output(self) -> None:
        self.input = self.input.rename(self.root / "signed.aaxplugin")
        result = self.run_sign()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "Output.aaxplugin/Contents/MacOS/plugin").is_file())

    def test_vendor_copy_error_stops_before_verification(self) -> None:
        self._tool("cp", '/bin/cp "$@"\nif [[ $1 == -R ]]; then exit 23; fi\n')
        result = self.run_sign()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("PACE signing failed", result.stderr)
        self.assertNotIn("wraptool verify", self.log.read_text(encoding="utf-8"))
        self.assertFalse((self.root / "Output.aaxplugin").exists())

    def test_failures_leave_no_output_and_do_not_wrap_after_codesign_failure(self) -> None:
        self._tool("codesign", 'printf "codesign %s\\n" "$*" >> "$CALLS"\nexit 1\n')
        output = self.root / "Failed.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())
        self.assertNotIn("wraptool", self.log.read_text(encoding="utf-8"))

    def test_a_pace_failure_is_shown_without_the_number(self) -> None:
        output = self.root / "Failed.aaxplugin"
        with mock.patch.dict(os.environ, {"FAIL_SIGN": "1"}):
            result = self.run_sign(output=output)
        self.assertEqual(result.returncode, 1)
        self.assertFalse(output.exists())
        self.assertIn("no iLok", result.stderr)
        self.assertNotIn("CUSTOMER-SECRET", result.stdout + result.stderr)

    def test_private_umask_preserves_traversal_and_resource_modes(self) -> None:
        result = self.run_sign(mask=0o077)
        self.assertEqual(result.returncode, 0, result.stderr)
        out = self.root / "Output.aaxplugin"
        for path in [self.input, *self.input.rglob("*")]:
            copy = out / path.relative_to(self.input)
            self.assertEqual(copy.stat().st_mode, path.stat().st_mode, path)
        self.assertEqual((out / "Contents/Resources/license").read_text(encoding="utf-8"), "canonical")

    def test_corrupt_copy_is_rejected_before_signing(self) -> None:
        # On macOS a symlink inherits the creating process's umask.
        # A signer recreating the same link under 022 must still succeed.
        subprocess.run(["ln", "-s", "license", self.input / "Contents/Resources/alias"],
                       check=True, umask=0o077)
        control = self.root / "Symlink.aaxplugin"
        result = self.run_sign(output=control, mask=0o077)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(os.readlink(control / "Contents/Resources/alias"), "license")
        damages = (
            'chmod 600 "$dst/Contents/Resources/license"',
            'printf different >"$dst/Contents/Resources/license"',
            'touch "$dst/Contents/extra"',
            'ln -sf elsewhere "$dst/Contents/Resources/alias"',
            'chmod 700 "$dst"',
        )
        for index, damage in enumerate(damages):
            with self.subTest(damage=damage):
                self.log.unlink(missing_ok=True)
                output = self.root / f"BadCopy{index}.aaxplugin"
                self._tool("cp", '/bin/cp "$@"\ndst="${!#}"\n' + damage + '\n')
                result = self.run_sign(output=output, mask=0o077)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.log.exists(), "must reject before codesign")
                self.assertFalse(output.exists())

    def test_changed_mode_in_vendor_copy_is_rejected(self) -> None:
        with mock.patch.dict(os.environ, {"BREAK_OUTPUT_MODE": "1"}):
            result = self.run_sign()
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.root / "Output.aaxplugin").exists())

    def test_observed_sign_only_response(self) -> None:
        # Non-identifying fields from verify -i. Values are synthetic.
        response = ("Using the default wraptool account for this operation: example\n"
                    "The digital signature was verified:\n"
                    "  Signature version: 1\n"
                    "  Product name: Test\u00a0product\n"
                    "  Date Signed local: 11:30\u202fPM\n"
                    "  Date signed GMT: example\n\n"
                    "The binary was signed, but not wrapped.")
        self.wraptool.write_text(FAKE_WRAPTOOL.replace(
            "The binary was signed, but not wrapped.", response), encoding="utf-8")
        result = self.run_sign()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_unsigned_negated_or_conflicting_status_never_creates_output(self) -> None:
        ok = "The binary was signed, but not wrapped."
        for index, response in enumerate((
            "The binary was unsigned, but not wrapped.", "Not " + ok, ok + " almost",
            "The binary was signed and wrapped.", ok + "\n" + ok,
            ok + "\nThe digital signature could not be verified.",
            ok + "\nVerify operation did not succeed.", ok + "\nSignature verification: FAIL",
            ok + "\nUnknown status", "The binary was wrapped.\n" + ok,
            ok + "\n  Product name: x\n  Product name: y",
            ok + "\n  Signer name: x\r",
            ok + "\n  Signer name: x\u2028Signature verification: FAIL",
            ok.replace("was signed", "was\u00a0signed"),
        )):
            with self.subTest(output=response):
                output = self.root / f"BadStatus{index}.aaxplugin"
                self.wraptool.write_text(FAKE_WRAPTOOL.replace(ok, response), encoding="utf-8")
                result = self.run_sign(output=output)
                self.assertNotEqual(result.returncode, 0, response)
                self.assertFalse(output.exists())
                self.assertNotIn("CUSTOMER-SECRET", result.stdout + result.stderr)

    def test_vendor_stream_must_be_intact_and_exit_successfully(self) -> None:
        good = "The binary was signed, but not wrapped."
        emit = f"echo '{good}'; exit 0"
        for index, body in enumerate((
            f"echo '{good}'; exit 14",
            r"printf 'The binary was signed, but not wrapped.\000\n'; exit 0",
            r"printf 'The binary was signed, but not wrapped.\n\377\n'; exit 0",
        )):
            with self.subTest(case=index):
                output = self.root / f"BadStream{index}.aaxplugin"
                self.wraptool.write_text(FAKE_WRAPTOOL.replace(emit, body), encoding="utf-8")
                result = self.run_sign(output=output)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(output.exists())
                self.assertNotIn("CUSTOMER-SECRET", result.stdout + result.stderr)

    def test_verify_failure_leaves_no_output(self) -> None:
        self.wraptool.write_text(FAKE_WRAPTOOL.replace("then echo", "then exit 3; echo"), encoding="utf-8")
        self.wraptool.chmod(self.wraptool.stat().st_mode | stat.S_IXUSR)
        output = self.root / "Failed.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())

    def test_missing_customer_number_is_noninteractive_and_leaves_no_output(self) -> None:
        self._tool("security", 'exit 1\n')
        output = self.root / "Missing.aaxplugin"
        result = self.run_sign(output=output)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())
        self.assertNotIn("CUSTOMER-SECRET", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
