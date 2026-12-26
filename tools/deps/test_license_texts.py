#!/usr/bin/env python3
"""Tests for license_texts.py and the texts bundled_license_texts.py writes."""
from __future__ import annotations

import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "deps"))
import audit  # noqa: E402
import bundled_license_texts as bundled  # noqa: E402
import license_texts  # noqa: E402
import notices  # noqa: E402

MANIFEST = json.loads((ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8"))
NOTICE = (ROOT / "NOTICE.md").read_text(encoding="utf-8")
END = "OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE."


def generated(name: str) -> str:
    return (ROOT / bundled.PATHS[name]).read_text(encoding="utf-8")


class TruncationTests(unittest.TestCase):
    def test_a_whole_license_further_down_does_not_hide_a_truncated_one(self) -> None:
        # Skia's own license without its disclaimer, beside the whole ones of its libraries.
        section = notices.notice_sections(NOTICE)["Skia"]
        self.assertEqual(license_texts.truncations(section), [])
        start, end = section.index("THIS SOFTWARE IS PROVIDED"), section.index(END) + len(END)
        cut = section[:start] + section[end:]
        self.assertIn(END, cut)  # libwebp's
        self.assertEqual(license_texts.truncations(cut), [
            "BSD-3-Clause text without 'this software is provided', 'possibility of such damage'"])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "NOTICE.md"
            path.write_text("## Skia\n" + cut, encoding="utf-8")
            with mock.patch.object(audit, "NOTICE_MD", path):
                self.assertEqual([name for name, _ in audit.find_notice_truncations()], ["Skia"])

    def test_abridged_zlib_and_mit_licenses(self) -> None:
        zlib = notices.notice_sections(NOTICE)["SDL3"]
        self.assertEqual(license_texts.truncations(zlib), [])
        self.assertEqual(len(license_texts.truncations(zlib.replace(
            "claim that you wrote the original software", "misuse it"))), 1)
        mit = notices.notice_sections(NOTICE)["CLAP"]
        self.assertEqual(license_texts.truncations(mit), [])
        self.assertEqual(len(license_texts.truncations(mit[:mit.index("IN NO EVENT")])), 1)

    def test_comment_marks_do_not_matter(self) -> None:
        bsd = notices.notice_sections(NOTICE)["Skia"].partition("Skia's m161")[0]
        for mark in ("// ", " * ", "# "):
            with self.subTest(mark=mark):
                commented = "".join(mark + line for line in bsd.splitlines(True))
                self.assertEqual(license_texts.truncations(commented), [])
                self.assertTrue(license_texts.truncations(commented[:commented.index("IN NO EVENT")]))


class BundledTextTests(unittest.TestCase):
    def test_the_checked_in_files_are_whole_and_for_the_pinned_versions(self) -> None:
        self.assertEqual(bundled.problems(MANIFEST), [])

    def test_a_moved_pin_fails(self) -> None:
        moved = copy.deepcopy(MANIFEST)
        bundled.dependency(moved, "Skia")["determinism"]["release_assets"]["linux-x64"]["sha256"] = "0" * 64
        bundled.dependency(moved, "SDL3")["upstream"]["commit"] = "0" * 40
        self.assertEqual([problem.partition(":")[0] for problem in bundled.problems(moved)],
                         ["Skia", "Dawn", "SDL3"])

    def test_a_truncated_missing_or_unlisted_file_fails(self) -> None:
        unlisted = copy.deepcopy(MANIFEST)
        del bundled.dependency(unlisted, "Dawn")["notice_texts"]
        self.assertEqual(len(bundled.problems(unlisted)), 1)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "tools/deps").mkdir(parents=True)
            for name in bundled.PATHS:
                (Path(tmp) / bundled.PATHS[name]).write_text(generated(name), encoding="utf-8")
            self.assertEqual(bundled.problems(MANIFEST, Path(tmp)), [])
            skia = Path(tmp) / bundled.PATHS["Skia"]
            skia.write_text(generated("Skia").replace(END, "", 1), encoding="utf-8")
            self.assertEqual(bundled.problems(MANIFEST, Path(tmp)),
                             ["Skia: the license texts are truncated or were edited"])
            skia.unlink()
            self.assertEqual(bundled.problems(MANIFEST, Path(tmp)),
                             ["Skia: 0 complete blocks of license texts, not one"])

    def test_the_libraries_inside_skia_dawn_and_sdl3_have_their_texts(self) -> None:
        for name, phrases in {
            "Skia": ("The FreeType Project LICENSE", "The Independent JPEG Group's JPEG software", "skcms:",
                     "spirv-cross:", "vulkanmemoryallocator:", "d3d12allocator:", "Francesco Zappa Nardelli"),
            "Dawn": ("spirv-tools:", '2019, "WebGPU native" developers'),
            "SDL3": ("Alan Ott, Signal 11 Software", "Adrien Descamps"),
        }.items():
            for phrase in phrases:
                with self.subTest(name=name, phrase=phrase):
                    self.assertIn(phrase, generated(name))


if __name__ == "__main__":
    unittest.main()
