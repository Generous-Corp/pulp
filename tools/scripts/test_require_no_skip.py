#!/usr/bin/env python3
from __future__ import annotations

import contextlib
import io
import pathlib
import sys
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).parent))

import require_no_skip


class RequireNoSkipTest(unittest.TestCase):
    def test_success_is_preserved(self) -> None:
        with mock.patch.object(
            require_no_skip.subprocess,
            "run",
            return_value=mock.Mock(returncode=0),
        ) as run:
            self.assertEqual(require_no_skip.run_required(["probe"]), 0)
        run.assert_called_once_with(["probe"], check=False)

    def test_probe_failure_is_preserved(self) -> None:
        with mock.patch.object(
            require_no_skip.subprocess,
            "run",
            return_value=mock.Mock(returncode=3),
        ):
            self.assertEqual(require_no_skip.run_required(["probe"]), 3)

    def test_skip_becomes_failure_with_explanation(self) -> None:
        with mock.patch.object(
            require_no_skip.subprocess,
            "run",
            return_value=mock.Mock(returncode=77),
        ), contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(require_no_skip.run_required(["probe"]), 1)
        self.assertIn("refusing qualification receipt", stderr.getvalue())

    def test_empty_command_is_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "probe command"):
            require_no_skip.run_required([])


if __name__ == "__main__":
    unittest.main()
