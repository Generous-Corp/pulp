#!/usr/bin/env python3
"""Tests for license_texts.py and the texts bundled_license_texts.py writes."""
from __future__ import annotations

import copy
import json
import re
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
        problems = license_texts.truncations(cut)
        self.assertEqual(len(problems), 1)
        self.assertIn("BSD-3-Clause", problems[0])
        self.assertIn("expected 'this software is provided by'", problems[0])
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

    def test_bundled_bodies_match_except_the_pinned_icu4j_excerpt(self) -> None:
        for name in bundled.PATHS:
            with self.subTest(name=name):
                problems = license_texts.truncations(generated(name))
                if name != "SDL3":
                    self.assertEqual(len(problems), 1)
                    self.assertIn("expected 'above copyright notice and this'", problems.pop())
                self.assertEqual(problems, [])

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


class SourceHostTests(unittest.TestCase):
    """Only the URL's host decides whether an upstream is GitHub."""

    COMMIT = "0" * 40
    HOSTILE = (
        "https://evil.example//github.com/x",
        "https://evil.example/?u=//github.com/x",
        "https://evil.example/github.com/x",
        "https://github.com.evil.example/x",
    )

    def test_a_github_remote_is_read_from_the_raw_host(self) -> None:
        address = bundled.source_address("https://github.com/o/r.git", self.COMMIT, "LICENSE")
        self.assertEqual(address, f"https://github.com/o/r/blob/{self.COMMIT}/LICENSE")
        with mock.patch.object(bundled, "download", return_value=b"text") as download:
            self.assertEqual(bundled.read_source(address), "text")
        download.assert_called_once_with(f"https://raw.githubusercontent.com/o/r/{self.COMMIT}/LICENSE")

    def test_github_preserves_blob_in_repository_and_file_components(self) -> None:
        for owner, repository in (("blob", "repo"), ("owner", "blob"), ("blob", "blob")):
            with self.subTest(owner=owner, repository=repository):
                path = "blob/LICENSE"
                address = bundled.source_address(
                    f"https://github.com/{owner}/{repository}.git", self.COMMIT, path)
                with mock.patch.object(bundled, "download", return_value=b"text") as download:
                    self.assertEqual(bundled.read_source(address), "text")
                download.assert_called_once_with(
                    f"https://raw.githubusercontent.com/{owner}/{repository}/{self.COMMIT}/{path}")

    def test_github_rejects_missing_blob_components_before_download(self) -> None:
        for path in ("", "/owner/repo/tree/ref/LICENSE", "/owner/repo/blob//LICENSE",
                     "/owner/repo/blob/ref/", "/owner//blob/ref/LICENSE"):
            with self.subTest(path=path):
                with mock.patch.object(bundled, "download") as download:
                    with self.assertRaisesRegex(ValueError, "expected a GitHub blob path"):
                        bundled.read_source("https://github.com" + path)
                download.assert_not_called()

    def test_github_elsewhere_in_the_url_is_not_github(self) -> None:
        for remote in self.HOSTILE:
            with self.subTest(remote=remote):
                address = bundled.source_address(remote, self.COMMIT, "LICENSE")
                self.assertEqual(address, f"{remote}/+/{self.COMMIT}/LICENSE")
                with mock.patch.object(bundled, "download", return_value=b"dGV4dA==") as download:
                    self.assertEqual(bundled.read_source(address), "text")
                download.assert_called_once_with(address + "?format=TEXT")


class SdkLicenseExpressionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.manifest, self.texts, errors = notices.build_manifest(
            MANIFEST["dependencies"], notices.notice_sections(NOTICE), "1.0.0")
        self.assertEqual(errors, [])

    def test_every_sdk_dependency_satisfies_its_declaration(self) -> None:
        for entry in self.manifest["entries"]:
            with self.subTest(name=entry["name"]):
                self.assertEqual(license_texts.missing_licenses(
                    entry["license"], self.texts[entry["license_text"]], NOTICE), [])

    def test_a_text_that_is_empty_or_cut_anywhere_fails(self) -> None:
        for name, last in {"yoga": "dealings in", "serd": "PERFORMANCE", "nanosvg": "removed or altered",
                           "inter": "OTHER DEALINGS", "pugixml": "DEALINGS IN", "icu": "USE OR PERFORMANCE",
                           "dr-libs": "OTHER DEALINGS"}.items():
            whole = self.texts[f"licenses/{name}.txt"]
            declared = next(entry["license"] for entry in self.manifest["entries"]
                            if entry["license_text"] == f"licenses/{name}.txt")
            self.assertEqual(license_texts.missing_licenses(declared, whole, NOTICE), [])
            end = whole.lower().index(last.lower())
            for size in range(0, end, max(1, end // 25)):
                with self.subTest(name=name, size=size):
                    self.assertTrue(license_texts.missing_licenses(declared, whole[:size], NOTICE))

    def test_source_and_archive_with_a_truncated_bsd_notice_fail(self) -> None:
        source = notices.notice_sections(NOTICE)["V8"]
        cut = source.replace(
            "   * Neither the name of Google Inc. nor the names of its\n"
            "     contributors may be used to endorse or promote products derived\n"
            "     from this software without specific prior written permission.\n",
            "",
        )
        self.assertTrue(license_texts.missing_licenses("BSD-3-Clause", cut, cut))

    def test_source_and_archive_with_a_cut_mit_disclaimer_fail(self) -> None:
        source = notices.notice_sections(NOTICE)["Yoga"]
        cut = source[:source.rfind("\nSOFTWARE.")]
        self.assertTrue(license_texts.missing_licenses("MIT", cut, cut))

    def test_every_sentence_of_each_template_is_required(self) -> None:
        def check(family: str, body: str) -> list[str]:
            if family == "Apache-2.0":
                appendix = f"{license_texts.APACHE_APPENDIX}\n```\n{body}\n```\n"
                return license_texts.missing_licenses(
                    family, self.texts["licenses/audiounitsdk.txt"], appendix)
            if family == "0BSD":
                body = "0BSD License\n" + body
            return license_texts.missing_licenses(family, body, "")

        for family, forms in license_texts.templates().items():
            for variant, body in enumerate(forms):
                with self.subTest(family=family, variant=variant):
                    self.assertEqual(check(family, body), [])
                sentences = re.split(r"(?<=[.!?]) |(?<=conditions:) ", body)
                for index, sentence in enumerate(sentences):
                    with self.subTest(family=family, variant=variant, removed=sentence):
                        shortened = " ".join(sentences[:index] + sentences[index + 1:])
                        self.assertTrue(check(family, shortened))

    def test_added_words_in_the_last_paragraph_are_refused(self) -> None:
        mit = license_texts.templates()["MIT"][0]
        self.assertTrue(license_texts.missing_licenses("MIT", mit + " Additional terms apply.", ""))
        self.assertEqual(license_texts.missing_licenses("MIT", mit + "\n\nProject notes.", ""), [])

    def test_unknown_mit_variant_reports_the_first_differing_words(self) -> None:
        mit = self.texts["licenses/yoga.txt"].replace(
            "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.",
            "FITNESS FOR A PARTICULAR PURPOSE, AND NONINFRINGEMENT.",
        )
        declared, detail = license_texts.missing_licenses("MIT", mit, "")
        self.assertEqual(declared, "MIT")
        self.assertIn("expected 'purpose and noninfringement. in no'", detail)
        self.assertIn("found 'purpose, and noninfringement. in no'", detail)

    def test_spdx_grouping_precedence_and_malformed_expressions(self) -> None:
        isc = self.texts["licenses/serd.txt"]
        mit = self.texts["licenses/yoga.txt"]
        for expression, text, present in (
            ("ISC OR MIT", isc, True),
            ("ISC AND (MIT OR Zlib)", isc, False),
            ("(BSD-3-Clause AND ISC) OR MIT", mit, True),
            ("ISC OR MIT AND Zlib", isc, True),
            ("(ISC OR MIT) AND (Zlib OR (BSD-3-Clause AND MIT))", isc + mit, False),
            ("MIT WITH LLVM-exception", mit, False),
        ):
            with self.subTest(expression=expression):
                self.assertEqual(not license_texts.missing_licenses(expression, text, ""), present)
        for expression in ("MIT OR", "(MIT", "MIT XOR ISC", "MIT WITH )", "MIT | ISC"):
            with self.subTest(expression=expression), self.assertRaises(ValueError):
                license_texts.missing_licenses(expression, mit, "")

    def test_fragments_and_nested_licenses_do_not_satisfy_primary_declarations(self) -> None:
        for license_id, text, notice in (
            ("Apache-2.0", "Licensed under the Apache License, Version 2.0", "END OF TERMS AND CONDITIONS"),
            ("OFL-1.1", "see the Inter entry above for the full license text",
             "## Other Font\n" + self.texts["licenses/inter.txt"]),
            ("LicenseRef-PublicDomain", "This software is not in the public domain.", ""),
            ("MIT", license_texts.render("Bundle", ["pin"], self.texts["licenses/yoga.txt"]), ""),
        ):
            with self.subTest(license=license_id):
                self.assertEqual(license_texts.missing_licenses(license_id, text, notice), [license_id])

    def test_apache_reference_needs_the_named_license_and_complete_appendix(self) -> None:
        self.assertEqual(
            license_texts.missing_licenses(
                "Apache-2.0",
                "Licensed under the Apache License, Version 2.0",
                NOTICE,
            ),
            ["Apache-2.0"],
        )

    def test_library_inventory_folds_paths_and_rejects_unlisted_names(self) -> None:
        self.assertEqual(
            list(license_texts.uncovered_libraries(
                {"pulp-sdk/lib/libSDL3-static.SO", "pulp-sdk/bin/new.DLL"},
                set(),
                "linux-x64",
                [{"required_by": ["SDL3-static"]}],
            )),
            ["pulp-sdk/bin/new.DLL"],
        )

    def test_oversize_notice_is_rejected_before_license_scanning(self) -> None:
        with self.assertRaises(ValueError):
            license_texts.truncations("x" * (license_texts.MAX_NOTICE_BYTES + 1))

    def test_source_lines_cannot_consume_the_digest_or_body(self) -> None:
        body = "source extra\ntext\n"
        valid = license_texts.render("Bundle", ["pin"], body)
        malformed = valid.replace("texts sha256 ", "unexpected header\ntexts sha256 ")
        text = malformed + valid.replace("Bundle", "Second")
        self.assertEqual(license_texts.block_problems("Bundle", text, ["pin"]),
                         ["Bundle: 0 complete blocks of license texts, not one"])
        self.assertEqual(license_texts.block_problems("Second", text, ["pin"]), [])


if __name__ == "__main__":
    unittest.main()
