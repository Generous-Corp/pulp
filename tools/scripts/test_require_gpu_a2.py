#!/usr/bin/env python3
from __future__ import annotations

import contextlib
import io
import pathlib
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).parent))

import require_gpu_a2


class RequireGpuA2Test(unittest.TestCase):
    def test_identity_and_probe_success(self) -> None:
        with mock.patch.object(
            require_gpu_a2.subprocess,
            "run",
            side_effect=[mock.Mock(returncode=0), mock.Mock(returncode=0)],
        ) as run:
            self.assertEqual(
                require_gpu_a2.run_required(["identity"], ["probe"]), 0
            )
        self.assertEqual(run.call_count, 2)
        self.assertEqual(run.call_args_list[0].args[0], ["identity"])
        self.assertEqual(run.call_args_list[1].args[0], ["probe"])

    def test_identity_failure_prevents_probe(self) -> None:
        with mock.patch.object(
            require_gpu_a2.subprocess,
            "run",
            return_value=mock.Mock(returncode=3),
        ) as run, contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(
                require_gpu_a2.run_required(["identity"], ["probe"]), 3
            )
        run.assert_called_once()
        self.assertIn("identity prerequisite failed", stderr.getvalue())

    def test_identity_skip_is_hard_failure(self) -> None:
        with mock.patch.object(
            require_gpu_a2.subprocess,
            "run",
            return_value=mock.Mock(returncode=77),
        ):
            self.assertEqual(
                require_gpu_a2.run_required(["identity"], ["probe"]), 1
            )

    def test_probe_skip_is_hard_failure(self) -> None:
        with mock.patch.object(
            require_gpu_a2.subprocess,
            "run",
            side_effect=[mock.Mock(returncode=0), mock.Mock(returncode=77)],
        ), contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(
                require_gpu_a2.run_required(["identity"], ["probe"]), 1
            )
        self.assertIn("refusing qualification receipt", stderr.getvalue())

    def test_empty_identity_command_is_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "identity prerequisite"):
            require_gpu_a2.run_required([], ["probe"])

    def test_empty_probe_command_is_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "probe command"):
            require_gpu_a2.run_required(["identity"], [])

    def test_cli_delimits_identity_flags_from_probe(self) -> None:
        identity = [
            "python3",
            "gpu_audio_provider_identity.py",
            "verify",
            "--manifest",
            "manifest.json",
            "--platform",
            "darwin-arm64",
            "--skia-dir",
            "skia",
            "--dawn-header",
            "dawn.h",
            "--dawn-library",
            "dawn.a",
            "--configured-receipt",
            "configured.json",
            "--prelink-receipt",
            "prelink.json",
            "--executable",
            "probe",
            "--receipt",
            "bound.json",
        ]
        with mock.patch.object(
            require_gpu_a2.subprocess,
            "run",
            side_effect=[mock.Mock(returncode=0), mock.Mock(returncode=0)],
        ) as run:
            self.assertEqual(
                require_gpu_a2.main(["--identity", *identity, "--probe", "probe"]),
                0,
            )
        self.assertEqual(run.call_args_list[0].args[0], identity)
        self.assertEqual(run.call_args_list[1].args[0], ["probe"])


if __name__ == "__main__":
    unittest.main()
