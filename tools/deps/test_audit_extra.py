#!/usr/bin/env python3
"""Additional focused tests for tools/deps/audit.py."""

from __future__ import annotations

import io
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]

sys.path.insert(0, str(ROOT / "tools" / "deps"))
import audit  # noqa: E402
import v8_notices  # noqa: E402


class ParserEdgeTests(unittest.TestCase):
    def test_dependencies_md_tolerates_empty_cell_lists(self) -> None:
        class EmptyCellsLine:
            def strip(self, chars: str | None = None) -> "EmptyCellsLine":
                return self

            def startswith(self, prefix: str) -> bool:
                return prefix == "|"

            def split(self, sep: str | None = None, maxsplit: int = -1) -> list[str]:
                return []

        class TextWithEmptyCells:
            def splitlines(self) -> list[EmptyCellsLine]:
                return [EmptyCellsLine()]

        class PathLike:
            def read_text(self) -> TextWithEmptyCells:
                return TextWithEmptyCells()

        with mock.patch.object(audit, "DEPENDENCIES_MD", PathLike()):
            self.assertEqual(audit.parse_dependencies_md(), set())

    def test_dependencies_md_skips_headers_and_separator_rows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            deps_md = Path(td) / "DEPENDENCIES.md"
            deps_md.write_text(
                textwrap.dedent(
                    """\
                    Intro text
                    | Name | Version |
                    | ---- | ------- |
                    | ------ | ------- |
                    | SDK | Notes |
                    | Real Dep | 1.0 |
                    | ----- | ignored |
                    """
                ),
                encoding="utf-8",
            )

            with mock.patch.object(audit, "DEPENDENCIES_MD", deps_md):
                self.assertEqual(audit.parse_dependencies_md(), {"Real Dep"})

    def test_licensing_md_tolerates_empty_cell_lists(self) -> None:
        class EmptyCellsLine:
            def strip(self, chars: str | None = None) -> "EmptyCellsLine":
                return self

            def startswith(self, prefix: str) -> bool:
                return prefix == "|"

            def split(self, sep: str | None = None, maxsplit: int = -1) -> list[str]:
                return []

        class TextWithEmptyCells:
            def splitlines(self) -> list[EmptyCellsLine]:
                return [EmptyCellsLine()]

        class PathLike:
            def read_text(self) -> TextWithEmptyCells:
                return TextWithEmptyCells()

        with mock.patch.object(audit, "LICENSING_MD", PathLike()):
            self.assertEqual(audit.parse_licensing_md(), set())

    def test_manifest_alias_set_includes_explicit_default_and_normalised_names(self) -> None:
        aliases = audit.manifest_alias_set({
            "name": "Highway",
            "external_names": ["HWY custom"],
        })

        self.assertIn("highway", aliases)
        self.assertIn("hwy", aliases)
        self.assertIn("hwycustom", aliases)

    def test_missing_manifest_source_paths_return_empty(self) -> None:
        missing = Path(tempfile.gettempdir()) / "pulp-audit-missing-fixture"
        self.assertFalse(missing.exists())

        with mock.patch.object(audit, "REQUIREMENTS_DOCS", missing), \
             mock.patch.object(audit, "MKDOCS_YML", missing), \
             mock.patch.object(audit, "EXTERNAL_DIR", missing):
            self.assertEqual(audit.parse_requirements_docs(), [])
            self.assertEqual(audit.parse_mkdocs_yml(), [])
            self.assertEqual(audit.parse_external_dirs(), [])

        self.assertEqual(audit.parse_fetchcontent(missing), [])

    def test_requirements_parser_ignores_unparseable_lines(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            req = Path(td) / "requirements.txt"
            req.write_text(
                textwrap.dedent(
                    """\
                    @not-a-package
                    valid-package[extra]>=1.0 ; python_version >= "3.11"
                    """
                ),
                encoding="utf-8",
            )

            with mock.patch.object(audit, "REQUIREMENTS_DOCS", req):
                declared = audit.parse_requirements_docs()

        self.assertEqual([dep.name for dep in declared], ["valid-package"])

    def test_external_dir_parser_skips_files_hidden_and_ignored_dirs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            external = Path(td) / "external"
            external.mkdir()
            (external / "README.md").write_text("not a directory\n", encoding="utf-8")
            (external / ".cache").mkdir()
            (external / "fonts").mkdir()
            (external / "actual-dep").mkdir()

            with mock.patch.object(audit, "EXTERNAL_DIR", external):
                declared = audit.parse_external_dirs()

        self.assertEqual(
            declared,
            [audit.DeclaredDep("actual-dep", "external/", "actual-dep/")],
        )

    def test_redistributed_tooling_parser_detects_gradle_wrapper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            wrapper = Path(td) / "gradle-wrapper.jar"
            wrapper.write_bytes(b"fixture")
            with mock.patch.object(audit, "GRADLE_WRAPPER_JAR", wrapper):
                declared = audit.parse_redistributed_tooling()

        self.assertEqual(
            declared,
            [audit.DeclaredDep(
                "Gradle Wrapper",
                "android/gradle/wrapper/gradle-wrapper.jar",
                "redistributed binary",
            )],
        )

    def test_redistributed_tooling_parser_ignores_missing_wrapper(self) -> None:
        missing = Path(tempfile.gettempdir()) / "pulp-missing-gradle-wrapper.jar"
        self.assertFalse(missing.exists())
        with mock.patch.object(audit, "GRADLE_WRAPPER_JAR", missing):
            self.assertEqual(audit.parse_redistributed_tooling(), [])

    def test_collect_declared_restores_globals_after_extra_inputs(self) -> None:
        original = (
            audit.REQUIREMENTS_DOCS,
            audit.MKDOCS_YML,
            list(audit.EXTRA_CMAKELISTS),
            audit.ROOT_CMAKELISTS,
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            req = root / "requirements.txt"
            mkdocs = root / "mkdocs.yml"
            cmake = root / "CMakeLists.txt"
            req.write_text("temp-package==1\n", encoding="utf-8")
            mkdocs.write_text("site_name: Temp\n", encoding="utf-8")
            cmake.write_text("# none\n", encoding="utf-8")
            with mock.patch.object(audit, "EXTERNAL_DIR", root / "missing-external"):
                declared = audit.collect_declared(
                    extra_requirements=req,
                    extra_mkdocs=mkdocs,
                    extra_cmake=[cmake],
                )

        self.assertIn("temp-package", {dep.name for dep in declared})
        self.assertEqual(
            (
                audit.REQUIREMENTS_DOCS,
                audit.MKDOCS_YML,
                audit.EXTRA_CMAKELISTS,
                audit.ROOT_CMAKELISTS,
            ),
            original,
        )


class UpstreamStatusTests(unittest.TestCase):
    def test_run_git_ls_remote_returns_stdout_and_raises_on_failure(self) -> None:
        completed = subprocess.CompletedProcess(
            args=["git"],
            returncode=0,
            stdout="abc123\tHEAD\n",
            stderr="",
        )
        with mock.patch.object(audit.subprocess, "run", return_value=completed) as run:
            self.assertEqual(
                audit.run_git_ls_remote("https://example.invalid/repo.git", "HEAD"),
                "abc123\tHEAD",
            )

        self.assertEqual(run.call_args.args[0][-1], "HEAD")
        with mock.patch.object(
            audit.subprocess,
            "run",
            side_effect=subprocess.TimeoutExpired(["git"], 5),
        ):
            with self.assertRaises(audit.GitLookupFailed):
                audit.run_git_ls_remote("repo", "HEAD")
        with mock.patch.object(
            audit.subprocess,
            "run",
            side_effect=subprocess.CalledProcessError(1, ["git"]),
        ):
            with self.assertRaises(audit.GitLookupFailed):
                audit.run_git_ls_remote("repo", "HEAD")

    def test_semver_and_latest_tag_select_highest_parseable_tag(self) -> None:
        output = textwrap.dedent(
            """\
            abc\trefs/tags/v1.2.0
            def\trefs/tags/not-a-version
            ghi\trefs/tags/2.0.1

            """
        )
        with mock.patch.object(audit, "run_git_ls_remote", return_value=output):
            self.assertEqual(audit.latest_semver_tag("repo"), "2.0.1")

        self.assertEqual(audit.semver_key("release-3.4.5"), (3, 4, 5))
        self.assertIsNone(audit.semver_key("release"))
        with mock.patch.object(audit, "run_git_ls_remote", return_value=""):
            self.assertIsNone(audit.latest_semver_tag("repo"))

    def test_upstream_status_handles_all_kinds(self) -> None:
        def dep(kind: str, ref: str | None = None) -> dict:
            upstream = {"kind": kind}
            if ref is not None:
                upstream["ref"] = ref
            return {"repository": "repo", "upstream": upstream}

        with mock.patch.object(
            audit,
            "run_git_ls_remote",
            side_effect=[
                "1234567890abcdef\tHEAD",
                "",
                "abcdef1234567890\trefs/heads/main",
                "",
                "tagsha\trefs/tags/v1.0.0",
                "",
                "",
                "",
            ],
        ), mock.patch.object(
            audit,
            "latest_semver_tag",
            side_effect=["v1.2.0", "v1.0.0", None],
        ):
            self.assertEqual(audit.upstream_status(dep("none")), "manual")
            self.assertEqual(audit.upstream_status(dep("git-head")), "1234567890ab")
            self.assertEqual(audit.upstream_status(dep("git-head")), "missing")
            self.assertEqual(audit.upstream_status(dep("git-branch", "main")), "main @ abcdef123456")
            self.assertEqual(audit.upstream_status(dep("git-branch", "dev")), "dev @ missing")
            self.assertEqual(
                audit.upstream_status(dep("git-tag", "v1.0.0")),
                "present; latest=v1.2.0",
            )
            self.assertEqual(audit.upstream_status(dep("git-tag", "v1.0.0")), "missing")
            self.assertEqual(audit.upstream_status(dep("git-tag", "v1.0.0")), "missing")
            self.assertEqual(audit.upstream_status(dep("other")), "unknown")

    def test_threejs_drift_is_measured_against_releases(self) -> None:
        # Comparing with the moving development branch always differs from the
        # pin, so it cannot say that a newer release exists.
        dep = next(d for d in audit.load_manifest() if d["name"] == "three.js")
        with mock.patch.object(
            audit, "run_git_ls_remote", return_value="tagsha\trefs/tags/r183"
        ), mock.patch.object(audit, "github_latest_release", return_value="r188"):
            self.assertEqual(audit.upstream_status(dep), "present; latest=r188")


    def test_commit_pin_that_is_no_longer_a_tip_is_not_missing(self) -> None:
        dep = {"repository": "repo", "upstream": {"kind": "git-commit", "ref": "a" * 40}}
        for output, expected in (
            ("b" * 40 + "\tHEAD", "commit pin; age not compared"),
            ("a" * 40 + "\tHEAD", "present"),
            ("", "missing"),
        ):
            with mock.patch.object(audit, "run_git_ls_remote", return_value=output):
                self.assertEqual(audit.upstream_status(dep), expected)


class RenderingAndMainTests(unittest.TestCase):
    def test_render_markdown_includes_all_missing_sections(self) -> None:
        output = audit.render_markdown(
            [
                {
                    "name": "dep",
                    "version": "1",
                    "license": "MIT",
                    "source_kind": "vendored",
                    "upstream": "skipped",
                    "dependencies_md": "no",
                    "notice_md": "no",
                    "licensing_md": "no",
                }
            ],
            ["missing-deps"],
            ["missing-notice"],
            ["missing-license"],
            [
                audit.DeclaredDep("declared-with-location", "source.txt", "line 1"),
                audit.DeclaredDep("declared-no-location", "other.txt"),
            ],
        )

        self.assertIn("| dep | 1 | MIT | vendored | skipped | no | no | no |", output)
        self.assertIn("## Missing from DEPENDENCIES.md", output)
        self.assertIn("- missing-notice", output)
        self.assertIn("- missing-license", output)
        self.assertIn("`declared-with-location` from source.txt (line 1)", output)
        self.assertIn("`declared-no-location` from other.txt", output)

    def test_main_text_mode_reports_missing_sections_and_strict_failure(self) -> None:
        manifest = [
            {
                "name": "Missing Dep",
                "version": "1.0",
                "license": "MIT",
                "source_kind": "vendored",
                "repository": "repo",
                "upstream": {"kind": "none"},
                "documented_in_dependencies_md": True,
                "documented_in_notice_md": True,
            },
            {
                "name": "VST3-SDK",
                "version": "3",
                "license": "other",
                "source_kind": "sdk",
                "repository": "repo",
                "upstream": {"kind": "none"},
                "documented_in_dependencies_md": False,
                "documented_in_notice_md": True,
            },
        ]
        declared = [audit.DeclaredDep("unknown-declared", "fixture", "line 1")]

        with mock.patch.object(sys, "argv", ["audit.py", "--strict"]), \
             mock.patch.object(audit, "load_manifest", return_value=manifest), \
             mock.patch.object(audit, "parse_dependencies_md", return_value=set()), \
             mock.patch.object(audit, "parse_notice_md", return_value=set()), \
             mock.patch.object(audit, "parse_licensing_md", return_value={"VST3 SDK"}), \
             mock.patch.object(audit, "collect_declared", return_value=declared), \
             mock.patch.object(audit, "find_uncovered_declarations", return_value=declared), \
             mock.patch("sys.stdout", new_callable=io.StringIO) as stdout:
            rc = audit.main()

        output = stdout.getvalue()
        self.assertEqual(rc, 1)
        self.assertIn("Missing Dep: version=1.0", output)
        self.assertIn("Missing from DEPENDENCIES.md", output)
        self.assertIn("Missing from NOTICE.md", output)
        self.assertIn("Missing from docs/reference/licensing.md", output)
        self.assertIn("unknown-declared from fixture (line 1)", output)
        self.assertIn("VST3-SDK: version=3", output)
        self.assertIn("licensing.md=yes", output)

    def test_main_markdown_mode_uses_upstream_status_and_succeeds_without_strict(self) -> None:
        manifest = [
            {
                "name": "Documented",
                "version": "1.0",
                "license": "MIT",
                "source_kind": "vendored",
                "repository": "repo",
                "upstream": {"kind": "git-head"},
                "documented_in_dependencies_md": True,
                "documented_in_notice_md": True,
            },
        ]

        with mock.patch.object(
            sys,
            "argv",
            ["audit.py", "--check-upstream", "--format", "markdown"],
        ), mock.patch.object(audit, "load_manifest", return_value=manifest), \
             mock.patch.object(audit, "parse_dependencies_md", return_value={"Documented"}), \
             mock.patch.object(audit, "parse_notice_md", return_value={"Documented"}), \
             mock.patch.object(audit, "parse_licensing_md", return_value={"Documented"}), \
             mock.patch.object(audit, "collect_declared", return_value=[]), \
             mock.patch.object(audit, "find_uncovered_declarations", return_value=[]), \
             mock.patch.object(audit, "upstream_status", return_value="abcdef123456"), \
             mock.patch("sys.stdout", new_callable=io.StringIO) as stdout:
            rc = audit.main()

        self.assertEqual(rc, 0)
        self.assertIn("# Dependency Audit", stdout.getvalue())
        self.assertIn("abcdef123456", stdout.getvalue())


class V8NoticeTests(unittest.TestCase):
    MIT = ("Copyright (c) 2021 The Example Authors.\n\nPermission is hereby granted, free of charge, "
           "to any person\nobtaining a copy of this software")

    def setUp(self) -> None:
        self.v8 = {"name": "V8", "version": "v8-one", "determinism": {
            "release_metadata_url": "https://example.invalid/v8-one/metadata.json", "release_metadata_sha256": "a" * 64}}

    def manifest(self, platform: str = "mac", **changes: object) -> dict:
        remote = "https://example.invalid/"
        return {
            "archive": {"name": f"v8-{platform}-arm64-m161-1.zip"}, "exhaustive": True, "gaps": [],
            "target": {"platform": platform, "arch": "arm64"},
            "linked_objects": {
                "a.o": ["source:LICENSE", "source:third_party/simdutf/LICENSE"],
                "b.o": ["source:third_party/rust/chromium_crates_io/vendor/yoke-v0_8/LICENSE"],
                "local_rustc_sysroot/lib/rustlib/std.rlib": ["source:LICENSE"]},
            "licenses": {
                "source:LICENSE": {"text": "V8"},
                "source:third_party/simdutf/LICENSE": {"text": self.MIT},
                "source:third_party/rust/chromium_crates_io/vendor/yoke-v0_8/LICENSE": {"text": "UNICODE LICENSE V3"}},
            "repositories": {
                ".": {"commit": "1" * 40, "remote": remote + "v8.git"},
                "third_party/rust": {"commit": "2" * 40, "remote": remote + "rust"}},
            "toolchain_inputs": ["lib/libclang_rt.osx.a", "/library/vendor/libc-0.2.191/src/lib.rs"],
            **changes}

    def notice(self, manifests: list[dict]) -> str:
        return "before\n" + v8_notices.render(self.v8, v8_notices.components(manifests)) + "after\n"

    def test_lists_every_linked_component_with_its_pinned_license(self) -> None:
        self.assertEqual(v8_notices.components([self.manifest()]), [
            "- **libc 0.2.191 (in the Rust standard library)**: MIT OR Apache-2.0.",
            "- **LLVM compiler-rt**: Apache-2.0 WITH LLVM-exception.",
            "- **Rust standard library**: MIT OR Apache-2.0.",
            "- **simdutf**: MIT. Copyright (c) 2021 The Example Authors."
            " [LICENSE](https://example.invalid/v8/+/" + "1" * 40 + "/third_party/simdutf/LICENSE)",
            "- **yoke 0.8 (Rust)**: Unicode-3.0."
            " [LICENSE](https://example.invalid/rust/+/" + "2" * 40 + "/chromium_crates_io/vendor/yoke-v0_8/LICENSE)"])

    def test_names_the_platforms_of_a_component_not_linked_everywhere(self) -> None:
        other = self.manifest("ios-simulator", linked_objects={"a.o": ["source:LICENSE"]}, toolchain_inputs=[])
        self.assertTrue(all(line.endswith(" (mac-arm64 only)")
                            for line in v8_notices.components([self.manifest(), other])))
        self.assertIn(" (ios-simulator-arm64 only)", v8_notices.components([
            self.manifest("ios-simulator"), self.manifest(linked_objects={}, toolchain_inputs=[])])[0])

    def test_unknown_terms_stop_the_list(self) -> None:
        manifest = self.manifest()
        manifest["licenses"]["source:third_party/simdutf/LICENSE"]["text"] = "Ask first."
        with self.assertRaisesRegex(ValueError, "simdutf: no known license terms"):
            v8_notices.components([manifest])
        with self.assertRaisesRegex(ValueError, "vendors newcrate"):
            v8_notices.components([self.manifest(toolchain_inputs=["/library/vendor/newcrate-1.0.0/lib.rs"])])

    def test_borrowed_v8_code_keeps_its_own_entry(self) -> None:
        self.assertEqual(v8_notices.component("source:LICENSE.fdlibm"), "fdlibm")
        for path in ("LICENSE", "LICENSE.v8", "src/compiler/turboshaft/copying-phase.cc"):
            self.assertIsNone(v8_notices.component("source:" + path))

    def test_unplaced_license_files_stop_the_list(self) -> None:
        for key in ("builder:LICENSE", "generated:a.rs", "source:src/new/LICENSE", "source:COPYING", "source:NOTICE.txt"):
            with self.subTest(key), self.assertRaises(ValueError):
                v8_notices.component(key)

    def test_compiler_builtins_has_its_own_terms(self) -> None:
        inputs = ["/rust/library/compiler-builtins/libm/src/math/sin.rs"]
        self.assertIn("- **compiler_builtins (in the Rust standard library)**: MIT AND Apache-2.0 WITH LLVM-exception"
                      " AND (MIT OR Apache-2.0).", v8_notices.components([self.manifest(toolchain_inputs=inputs)]))

    def test_manifest_text_cannot_format_or_hide_the_notices(self) -> None:
        key = "source:third_party/simdutf/LICENSE"
        manifest = self.manifest()
        manifest["licenses"][key]["text"] = self.MIT.replace(
            "The Example Authors", "<script>x</script> <!-- [a](https://b.invalid) `*_~| www.c.invalid")
        line = next(line for line in v8_notices.components([manifest]) if "simdutf" in line)
        self.assertIn(r"&lt;script&gt;x&lt;/script&gt; &lt;!-- \[a\](https:\//b.invalid) \`\*\_\~\| www\.c.invalid", line)
        for char in ("\x1b", "\r", "\x85", "\u2028", "\u202e"):
            manifest["licenses"][key]["text"] = self.MIT.replace("Example", f"Exa{char}mple")
            with self.subTest(char), self.assertRaisesRegex(ValueError, "control character"):
                v8_notices.components([manifest])

    def test_paths_and_repositories_must_need_no_escaping(self) -> None:
        for path in ("third_party/a)b/LICENSE", "third_party/a\nb/LICENSE", "third_party/<b>/LICENSE", "third_party/../LICENSE"):
            with self.subTest(path), self.assertRaisesRegex(ValueError, "unexpected characters"):
                v8_notices.component("source:" + path)
        with self.assertRaisesRegex(ValueError, "unexpected characters"):
            v8_notices.components([self.manifest(toolchain_inputs=["/library/vendor/libc-0.2<!--/lib.rs"])])
        for field, value in (("remote", "https://x.invalid/)[a](b"), ("remote", "javascript:x"), ("commit", "main")):
            manifest = self.manifest()
            manifest["repositories"]["."][field] = value
            with self.subTest(value), self.assertRaisesRegex(ValueError, "unexpected characters"):
                v8_notices.components([manifest])

    def test_one_unrecognised_file_of_a_component_is_reported(self) -> None:
        manifest = self.manifest()
        manifest["linked_objects"]["a.o"].append("source:third_party/simdutf/license.html")
        manifest["licenses"]["source:third_party/simdutf/license.html"] = {"text": "Moved."}
        with mock.patch("sys.stderr", new_callable=io.StringIO) as stderr:
            v8_notices.components([manifest])
        self.assertIn("simdutf: no known license terms in third_party/simdutf/license.html", stderr.getvalue())

    def test_release_must_have_a_complete_manifest_for_every_archive(self) -> None:
        name = "v8-mac-arm64-m161-1.zip.legal.sha256-" + "b" * 64 + ".json"
        archive = "v8-mac-arm64-m161-1.zip"
        metadata = {"assets": [archive], "provenance": {archive: {"legal_manifest": name}}}
        with mock.patch.object(v8_notices, "fetch", side_effect=[metadata, self.manifest()]) as fetch:
            self.assertEqual(len(v8_notices.legal_manifests(self.v8)), 1)
        self.assertEqual(fetch.call_args.args, ("https://example.invalid/v8-one/" + name, "b" * 64))
        for changes in ({"gaps": ["x"]}, {"exhaustive": False}, {"archive": {"name": "ios.zip"}}):
            with self.subTest(changes), self.assertRaisesRegex(ValueError, "not a complete manifest"), \
                    mock.patch.object(v8_notices, "fetch", side_effect=[metadata, self.manifest(**changes)]):
                v8_notices.legal_manifests(self.v8)
        metadata["assets"].append("ios.zip")
        with self.assertRaisesRegex(ValueError, "every archive"), \
                mock.patch.object(v8_notices, "fetch", side_effect=[metadata]):
            v8_notices.legal_manifests(self.v8)

    def test_download_must_match_its_digest(self) -> None:
        with mock.patch.object(v8_notices.urllib.request, "urlopen", return_value=io.BytesIO(b"{}")), \
                self.assertRaisesRegex(ValueError, "does not have SHA-256"):
            v8_notices.fetch("https://example.invalid/x", "0" * 64)

    def test_offline_check_finds_a_moved_pin_a_hand_edit_and_a_missing_list(self) -> None:
        notice = self.notice([self.manifest()])
        self.assertEqual(v8_notices.problems(self.v8, notice), [])
        self.assertIn("edited by hand", v8_notices.problems(self.v8, notice.replace("- **simdutf**", "- **other**"))[0])
        self.assertIn("exactly one", v8_notices.problems(self.v8, "no list")[0])
        self.assertIn("exactly one", v8_notices.problems(self.v8, notice * 2)[0])
        moved = {**self.v8, "version": "v8-two"}
        self.assertIn("v8-two is pinned", v8_notices.problems(moved, notice)[0])
        rebuilt = {**self.v8, "determinism": {**self.v8["determinism"], "release_metadata_sha256": "c" * 64}}
        self.assertEqual(len(v8_notices.problems(rebuilt, notice)), 1)

    def test_checked_in_list_is_for_the_pinned_v8(self) -> None:
        v8 = next(dep for dep in audit.load_manifest() if dep["name"] == "V8")
        self.assertEqual(v8_notices.problems(v8, (ROOT / "NOTICE.md").read_text(encoding="utf-8")), [])


if __name__ == "__main__":
    unittest.main()
