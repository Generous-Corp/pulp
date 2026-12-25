#!/usr/bin/env python3
"""Tests for license_texts.py and the texts bundled_license_texts.py writes."""
from __future__ import annotations

import copy
import hashlib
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
PLATFORMS = json.loads((ROOT / "tools/scripts/release_product_matrix.json").read_text(encoding="utf-8"))["platforms"]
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


class SdkTests(unittest.TestCase):
    """The packaging check, on the notices this checkout installs."""

    MEMBERS = ("pulp-sdk/lib/libSDL3.a", "pulp-sdk/lib/libyogacore.a", "pulp-sdk/lib/libwgpu_native.so",
               "pulp-sdk/lib/libpulp-canvas.a", "pulp-sdk/external/skia-build/build/x/lib/libskia.a")

    def setUp(self) -> None:
        manifest, texts, errors = notices.build_manifest(
            MANIFEST["dependencies"], notices.notice_sections(NOTICE), "1.0.0")
        self.assertEqual(errors, [])
        self.manifest, self.texts = manifest, {license_texts.NOTICES + rel: text for rel, text in texts.items()}

    def problems(self, platform: str = "linux-x64", members: tuple[str, ...] = MEMBERS) -> list[str]:
        for entry in self.manifest["entries"]:
            text = self.texts.get(license_texts.NOTICES + entry["license_text"])
            if text is not None:
                entry["sha256"] = hashlib.sha256(text.encode()).hexdigest()
        files = {**self.texts, "pulp-sdk/NOTICE.md": NOTICE,
                 license_texts.NOTICES + "notices.json": json.dumps(self.manifest)}
        return license_texts.sdk_problems(members, lambda name: files[name].encode(), platform)

    def test_every_platform_passes(self) -> None:
        for platform in PLATFORMS:
            with self.subTest(platform=platform):
                self.assertEqual(self.problems(platform), [])

    def test_a_truncated_text_fails_even_with_a_matching_digest(self) -> None:
        path = license_texts.NOTICES + "licenses/yoga.txt"
        self.texts[path] = self.texts[path][:self.texts[path].index("IN NO EVENT")]
        self.assertEqual(self.problems(), ["Yoga: MIT text without 'dealings in|use or performance of this software'",
                                           "Yoga: no whole MIT text"])

    def test_a_text_that_is_empty_or_cut_anywhere_fails(self) -> None:
        for name, last in {"yoga": "dealings in", "serd": "PERFORMANCE", "nanosvg": "removed or altered",
                           "inter": "OTHER DEALINGS", "pugixml": "DEALINGS IN", "icu": "USE OR PERFORMANCE",
                           "dr-libs": "OTHER DEALINGS"}.items():
            whole = self.texts[f"{license_texts.NOTICES}licenses/{name}.txt"]
            declared = next(entry["license"] for entry in self.manifest["entries"]
                            if entry["license_text"] == f"licenses/{name}.txt")
            self.assertEqual(license_texts.missing_licenses(declared, whole, NOTICE), [])
            end = whole.lower().index(last.lower())
            for size in range(0, end, max(1, end // 25)):
                with self.subTest(name=name, size=size):
                    self.assertEqual(license_texts.missing_licenses(declared, whole[:size], NOTICE), [declared])
        self.texts[license_texts.NOTICES + "licenses/yoga.txt"] = ""
        self.assertEqual(self.problems(), ["Yoga: no whole MIT text"])

    def test_a_text_without_its_conditions_fails(self) -> None:
        for name, start, end in (("yoga", "The above copyright notice", "THE SOFTWARE IS"),
                                 ("dawn", "1. Redistributions of", "THIS SOFTWARE IS")):
            path = f"{license_texts.NOTICES}licenses/{name}.txt"
            text = self.texts[path]
            with self.subTest(name=name):
                self.texts[path] = text[:text.index(start)] + text[text.index(end):]
                self.assertTrue(self.problems()[0].startswith(("Yoga: MIT text without", "Dawn: BSD-3-Clause text")))
            self.texts[path] = text

    def test_every_license_of_an_and_expression_is_needed(self) -> None:
        text = self.texts[license_texts.NOTICES + "licenses/serd.txt"]
        self.assertEqual(license_texts.missing_licenses("ISC OR MIT", text, ""), [])
        self.assertEqual(license_texts.missing_licenses("ISC AND (MIT OR Zlib)", text, ""), ["(MIT OR Zlib)"])
        self.assertEqual(license_texts.missing_licenses("Apache-2.0", "Licensed under the Apache License, Version 2.0",
                                                        ""), ["Apache-2.0"])

    def test_texts_missing_inside_skia_fail(self) -> None:
        path = license_texts.NOTICES + "licenses/skia.txt"
        self.texts[path] = self.texts[path].partition("License texts: Skia")[0]
        self.assertEqual(self.problems(), ["Skia: 0 complete blocks of license texts, not one"])

    def test_texts_for_another_skia_build_fail(self) -> None:
        self.assertEqual(len(self.problems("linux-riscv64")), 2)

    def test_a_library_without_an_entry_fails(self) -> None:
        self.assertEqual(self.problems(members=("pulp-sdk/lib/fastgltf.lib", "pulp-sdk/lib/newlib.lib")),
                         ["newlib: no entry in the notices manifest names this library"])

    def test_a_missing_or_changed_text_file_fails(self) -> None:
        with mock.patch.object(hashlib, "sha256", return_value=mock.Mock(hexdigest=lambda: "0" * 64)):
            files = {**self.texts, "pulp-sdk/NOTICE.md": NOTICE,
                     license_texts.NOTICES + "notices.json": json.dumps(self.manifest)}
            changed = license_texts.sdk_problems((), lambda name: files[name].encode(), "linux-x64")
        self.assertIn("Yoga: the license text does not have the recorded SHA-256", changed)
        del self.texts[license_texts.NOTICES + "licenses/yoga.txt"]
        self.assertIn("missing or damaged", self.problems()[0])


if __name__ == "__main__":
    unittest.main()
