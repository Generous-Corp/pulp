#!/usr/bin/env python3
"""Negative controls for check_perfetto_consumer.py over planted nm listings."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_perfetto_consumer as cpc  # noqa: E402

REGISTRY = cpc.CATEGORY_REGISTRY
MUXER = "__ZN8perfetto8internal12TracingMuxer9instance_E"
IMPL = "__ZN8perfetto8internal16TracingMuxerImpl11InitializeEv"
STATE = "__ZN8perfetto20perfetto_track_event8internal24g_category_state_storageE"
OWN_TEMPLATE = ("__ZN8perfetto8internal10TrackEventIXadL_ZNS_20perfetto_track_event"
                "8internal17kCategoryRegistryEEEE20TraceForCategoryBodyIJmEEEvjRKT_")


def nm(defined: str, undefined: str, returncode: int = 0):
    def run(argv, **_):
        out = defined if argv[1] == "-U" else undefined
        return subprocess.CompletedProcess(argv, returncode, out, "boom" if returncode else "")
    return mock.patch.object(cpc.subprocess, "run", side_effect=run)


class Consumer(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.image = Path(self.dir.name) / "plugin"
        self.image.write_bytes(b"")
        self.uses = f"{REGISTRY}\n{MUXER}\n"

    def test_an_image_using_the_foundation_runtime_passes(self):
        with nm(f"0000000000001000 t {OWN_TEMPLATE}\n", self.uses):
            self.assertEqual(cpc.image_errors(self.image), [])
            self.assertEqual(cpc.main(["x", str(self.image)]), 0)

    def test_an_image_with_its_own_runtime_fails(self):
        for symbol in (MUXER, IMPL, REGISTRY, STATE):
            with self.subTest(symbol=symbol), nm(f"0000000000002000 t {symbol}\n", self.uses):
                errors = cpc.image_errors(self.image)
                self.assertTrue(any("defines Perfetto runtime state" in e for e in errors), errors)
                self.assertEqual(cpc.main(["x", str(self.image)]), 1)

    def test_an_image_that_does_not_trace_fails(self):
        with nm("", f"{MUXER}\n"):
            errors = cpc.image_errors(self.image)
        self.assertTrue(any("does not reference" in e for e in errors), errors)

    def test_an_unreadable_image_is_an_error(self):
        with nm("", "", returncode=1):
            self.assertEqual(cpc.main(["x", str(self.image)]), 2)
        self.assertEqual(cpc.main(["x", str(Path(self.dir.name) / "absent")]), 2)


if __name__ == "__main__":
    unittest.main()
