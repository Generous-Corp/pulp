#!/usr/bin/env python3
"""Unit tests for package registry validation helpers."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest import mock


ROOT = pathlib.Path(__file__).parent


def load_module(name: str, path: pathlib.Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


vr = load_module("validate_registry", ROOT / "validate_registry.py")
fc = load_module("freshness_check", ROOT / "freshness_check.py")


@contextlib.contextmanager
def argv(args: list[str]):
    old = sys.argv[:]
    sys.argv = args[:]
    try:
        yield
    finally:
        sys.argv = old


@contextlib.contextmanager
def module_attr(module, name: str, value):
    old = getattr(module, name)
    setattr(module, name, value)
    try:
        yield
    finally:
        setattr(module, name, old)


class ValidateRegistryTests(unittest.TestCase):
    def test_load_json_exits_for_missing_and_malformed_files(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            missing = pathlib.Path(td) / "missing.json"
            err = io.StringIO()
            with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as cm:
                vr.load_json(missing)
            self.assertEqual(cm.exception.code, 1)
            self.assertIn("not found", err.getvalue())

            malformed = pathlib.Path(td) / "bad.json"
            malformed.write_text("{not json", encoding="utf-8")
            err = io.StringIO()
            with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as cm:
                vr.load_json(malformed)
            self.assertEqual(cm.exception.code, 1)
            self.assertIn("ERROR:", err.getvalue())

    def test_structural_validation_reports_errors_and_warnings(self) -> None:
        registry = {
            "registry_version": 1,
            "packages": {
                "Bad_Slug": {
                    "version": "1.0.0",
                    "verification": {
                        "verified_version": "0.9.0",
                        "build_status": {"macOS-ARM64": "pass"},
                    },
                    "platforms": {},
                },
                "desktop-only": {
                    "version": "2.0.0",
                    "verification": {
                        "verified_version": "2.0.0",
                        "build_status": {"macOS-arm64": "pass"},
                    },
                    "platforms": {"macOS": {}, "Windows": {}},
                },
            },
        }

        errors, warnings = vr.validate_structural(registry)

        self.assertIn("registry_version must be 2", errors)
        self.assertTrue(any("Bad_Slug: invalid slug" in error for error in errors))
        self.assertTrue(any("Bad_Slug: must have at least one platform" in error for error in errors))
        self.assertTrue(any("verified_version" in warning for warning in warnings))
        self.assertTrue(any("build_status key 'macOS-ARM64'" in warning for warning in warnings))
        self.assertTrue(any("desktop-only: no Android or iOS" in warning for warning in warnings))

    def test_license_validation_classifies_allowed_rejected_and_unknown(self) -> None:
        registry = {
            "packages": {
                "mit-lib": {"license": "MIT"},
                "gpl-lib": {"license": "GPL-3.0-only"},
                "custom-lib": {"license": "Custom-Proprietary"},
            }
        }

        errors, warnings = vr.validate_licenses(registry)

        self.assertEqual(len(errors), 1)
        self.assertIn("gpl-lib", errors[0])
        self.assertEqual(len(warnings), 1)
        self.assertIn("custom-lib", warnings[0])

    def test_schema_validation_reports_paths_and_skips_without_jsonschema(self) -> None:
        class FakeError:
            def __init__(self, path: list[str], message: str):
                self.absolute_path = path
                self.path = path
                self.message = message

        class FakeValidator:
            def __init__(self, schema: dict):
                self.schema = schema

            def iter_errors(self, registry: dict):
                return [
                    FakeError(["packages", "bad"], "bad package"),
                    FakeError([], "root problem"),
                ]

        fake_jsonschema = SimpleNamespace(Draft7Validator=FakeValidator)
        with mock.patch.dict(sys.modules, {"jsonschema": fake_jsonschema}):
            errors = vr.validate_schema({"packages": {}}, {})

        self.assertEqual(errors, ["  (root): root problem", "  packages.bad: bad package"])

        blocked_import = mock.patch("builtins.__import__", side_effect=ImportError("missing"))
        err = io.StringIO()
        with blocked_import, contextlib.redirect_stderr(err):
            self.assertEqual(vr.validate_schema({}, {}), [])
        self.assertIn("jsonschema not installed", err.getvalue())

    def test_main_valid_registry_reports_success(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            registry_path = root / "registry.json"
            schema_path = root / "schema.json"
            registry_path.write_text(
                json.dumps(
                    {
                        "registry_version": 2,
                        "packages": {
                            "mobile-ready": {
                                "version": "1.0.0",
                                "license": "MIT",
                                "verification": {
                                    "verified_version": "1.0.0",
                                    "build_status": {"macOS-arm64": "pass"},
                                },
                                "platforms": {"macOS": {}, "iOS": {}},
                                "overlaps_with_builtin": {"filters": ["biquad"]},
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            schema_path.write_text("{}", encoding="utf-8")

            out = io.StringIO()
            with module_attr(vr, "REGISTRY", registry_path), module_attr(vr, "SCHEMA", schema_path):
                with argv(["validate_registry.py", "--strict", "--check-licenses"]):
                    with contextlib.redirect_stdout(out):
                        rc = vr.main()

            self.assertEqual(rc, 0)
            text = out.getvalue()
            self.assertIn("mobile-ready", text)
            self.assertIn("1 packages validated, 0 errors, 0 warnings", text)

    def test_main_reports_schema_license_and_strict_warning_failures(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            registry_path = root / "registry.json"
            schema_path = root / "schema.json"
            registry_path.write_text(
                json.dumps(
                    {
                        "registry_version": 2,
                        "packages": {
                            "warning-only": {
                                "version": "1.0.0",
                                "license": "Custom",
                                "verification": {
                                    "verified_version": "0.9.0",
                                    "build_status": {"macOS-arm64": "pass"},
                                },
                                "platforms": {"iOS": {}},
                            },
                            "bad-license": {
                                "version": "1.0.0",
                                "license": "GPL-2.0-only",
                                "verification": {
                                    "verified_version": "1.0.0",
                                    "build_status": {"macOS-arm64": "pass"},
                                },
                                "platforms": {"Android": {}},
                            },
                        },
                    }
                ),
                encoding="utf-8",
            )
            schema_path.write_text("{}", encoding="utf-8")

            def fake_validate_schema(registry: dict, schema: dict) -> list[str]:
                return ["  packages.bad-license: invalid for test"]

            out = io.StringIO()
            with module_attr(vr, "REGISTRY", registry_path), module_attr(vr, "SCHEMA", schema_path):
                with mock.patch.object(vr, "validate_schema", fake_validate_schema):
                    with argv(["validate_registry.py", "--strict", "--check-licenses"]):
                        with contextlib.redirect_stdout(out):
                            rc = vr.main()

            text = out.getvalue()
            self.assertEqual(rc, 1)
            self.assertIn("Schema validation errors:", text)
            self.assertIn("warning-only", text)
            self.assertIn("Warnings:", text)
            self.assertIn("License errors:", text)
            self.assertIn("License warnings:", text)
            self.assertIn("bad-license", text)

            registry_path.write_text(
                json.dumps(
                    {
                        "registry_version": 2,
                        "packages": {
                            "warning-only": {
                                "version": "1.0.0",
                                "license": "MIT",
                                "verification": {
                                    "verified_version": "0.9.0",
                                    "build_status": {"macOS-arm64": "pass"},
                                },
                                "platforms": {"iOS": {}},
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            with module_attr(vr, "REGISTRY", registry_path), module_attr(vr, "SCHEMA", schema_path):
                with mock.patch.object(vr, "validate_schema", return_value=[]):
                    with argv(["validate_registry.py", "--strict"]):
                        with contextlib.redirect_stdout(io.StringIO()):
                            rc = vr.main()

            self.assertEqual(rc, 1)

    def test_main_reports_structural_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            registry_path = root / "registry.json"
            schema_path = root / "schema.json"
            registry_path.write_text(
                json.dumps(
                    {
                        "registry_version": 2,
                        "packages": {
                            "bad": {
                                "version": "1.0.0",
                                "license": "MIT",
                                "verification": {"verified_version": "1.0.0"},
                                "platforms": {},
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            schema_path.write_text("{}", encoding="utf-8")

            out = io.StringIO()
            with module_attr(vr, "REGISTRY", registry_path), module_attr(vr, "SCHEMA", schema_path):
                with mock.patch.object(vr, "validate_schema", return_value=[]):
                    with argv(["validate_registry.py"]):
                        with contextlib.redirect_stdout(out):
                            rc = vr.main()

            self.assertEqual(rc, 1)
            self.assertIn("Structural errors:", out.getvalue())
            self.assertIn("bad: must have at least one platform", out.getvalue())

    def test_validate_tool_registry_flags_managed_tool_without_pin(self) -> None:
        # A pulp-managed tool with no pinned_version has no version to update
        # from or override — the rule must flag it.
        errors = vr.validate_tool_registry(
            {
                "tools": {
                    "no-pin": {"managed_by_pulp": True, "pinned_version": ""},
                    "missing-pin": {"managed_by_pulp": True},
                }
            }
        )
        self.assertEqual(len(errors), 2)
        joined = "\n".join(errors)
        self.assertIn("no-pin", joined)
        self.assertIn("missing-pin", joined)
        self.assertIn("pinned_version", joined)

    def test_validate_tool_registry_accepts_pinned_and_exempts_unmanaged(self) -> None:
        errors = vr.validate_tool_registry(
            {
                "tools": {
                    # Managed + pinned → satisfies the update/override contract.
                    "good": {"managed_by_pulp": True, "pinned_version": "1.2.3"},
                    # Not pulp-managed → exempt even without a pin.
                    "external": {"managed_by_pulp": False},
                    "legacy": {},
                }
            }
        )
        self.assertEqual(errors, [])

    def test_validate_tool_registry_requires_sha256_on_every_binary_source(self) -> None:
        good = "a" * 64
        errors = vr.validate_tool_registry(
            {
                "tools": {
                    "tool": {
                        "managed_by_pulp": True,
                        "pinned_version": "1.0.0",
                        "binary_sources": {
                            "macOS-arm64": {"url_template": "https://e/x.zip", "sha256": good},
                            "Linux-x64": {"url_template": "https://e/x.tar.gz"},
                            "Windows-x64": {"url_template": "https://e/x.zip", "sha256": "A" * 64},
                            "Linux-arm64": {"url_template": "https://e/x.zip", "sha256": "ab12"},
                        },
                    }
                }
            }
        )
        joined = "\n".join(errors)
        self.assertEqual(len(errors), 3, joined)
        self.assertIn("binary_sources.Linux-x64 must declare 'sha256'", joined)
        self.assertIn("binary_sources.Windows-x64", joined)
        self.assertIn("binary_sources.Linux-arm64", joined)
        self.assertNotIn("macOS-arm64", joined)

    def test_binary_source_digest_rule_applies_to_unmanaged_tools_too(self) -> None:
        errors = vr.validate_tool_registry(
            {"tools": {"external": {"managed_by_pulp": False,
                                    "binary_sources": {"Linux-x64": {"url_template": "u"}}}}}
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("external: binary_sources.Linux-x64", errors[0])

    def test_code_owned_digests_must_match_the_owning_fetcher(self) -> None:
        digest = "b" * 64
        with tempfile.TemporaryDirectory() as td:
            owner = pathlib.Path(td) / "fetch.rs"
            owner.write_text(f'sha256: "{digest}",\n', encoding="utf-8")
            registry = {"tools": {"fetched": {"binary_sources": {
                "Linux-x64": {"sha256": digest}}}}}
            with module_attr(vr, "ROOT", pathlib.Path(td)), \
                    module_attr(vr, "CODE_OWNED_DIGESTS", {"fetched": owner}):
                self.assertEqual(vr.validate_code_owned_digests(registry), [])
                registry["tools"]["fetched"]["binary_sources"]["Linux-x64"]["sha256"] = "c" * 64
                errors = vr.validate_code_owned_digests(registry)
        self.assertEqual(len(errors), 1)
        self.assertIn("does not appear in fetch.rs", errors[0])

    def test_shipped_tool_registry_digests_are_complete_and_match_code(self) -> None:
        shipped = json.loads((ROOT / "tool-registry.json").read_text(encoding="utf-8"))
        sources = [s for t in shipped["tools"].values()
                   for s in (t.get("binary_sources") or {}).values()]
        self.assertTrue(sources, "control: the shipped registry has binary sources")
        self.assertEqual(vr.validate_tool_registry(shipped), [])
        self.assertEqual(vr.validate_code_owned_digests(shipped), [])

    def test_bundleable_requires_a_permissive_license(self) -> None:
        cases = {
            "gpl": ("GPL-3.0-or-later", False),
            "lgpl": ("LGPL-2.1-or-later", False),
            "agpl": ("AGPL-3.0-only", False),
            "prose": ("Google Chrome Terms of Service", False),
            "missing": (None, False),
            "empty": ("", False),
            "gpl-and-mit": ("MIT AND GPL-2.0-only", False),
            "mit": ("MIT", True),
            "dual": ("MIT OR Apache-2.0", True),
            "gpl-or-mit": ("(GPL-2.0-only OR MIT)", True),
            # AND binds tighter than OR, and parentheses group: these two
            # always require a GPL license.
            "gpl-and-group": ("GPL-3.0-only AND (MIT OR Apache-2.0)", False),
            "group-and-gpl": ("(MIT OR GPL-2.0-only) AND GPL-3.0-only", False),
            "and-group-or-mit": ("(MIT AND GPL-2.0-only) OR Apache-2.0", True),
            "precedence": ("MIT OR GPL-2.0-only AND GPL-3.0-only", True),
            "all-permissive-group": ("(MIT OR Apache-2.0) AND BSD-3-Clause", True),
            "with-exception": ("Apache-2.0 WITH LLVM-exception", False),
            "with-in-group": ("(Apache-2.0 WITH LLVM-exception) OR GPL-2.0-only", False),
            "with-then-or": ("Apache-2.0 WITH LLVM-exception OR MIT", False),
            "unbalanced": ("(MIT OR Apache-2.0", False),
            "dangling-or": ("MIT OR", False),
            "trailing-token": ("MIT Apache-2.0", False),
        }
        tools = {name: {"bundleable": True, "license": lic}
                 for name, (lic, _) in cases.items()}
        tools["unbundled-gpl"] = {"bundleable": False, "license": "GPL-3.0-only"}
        joined = "\n".join(vr.validate_tool_registry({"tools": tools}))
        for name, (_, allowed) in cases.items():
            with self.subTest(name=name):
                self.assertEqual(f"  {name}: 'bundleable: true'" in joined, not allowed, joined)
        self.assertNotIn("unbundled-gpl", joined)

    def test_shipped_tool_registry_bundles_nothing_copyleft(self) -> None:
        shipped = json.loads((ROOT / "tool-registry.json").read_text(encoding="utf-8"))
        self.assertIn("ffmpeg", shipped["tools"], "control: the registry lists ffmpeg")
        self.assertFalse(shipped["tools"]["ffmpeg"]["bundleable"])
        self.assertTrue(shipped["tools"]["ffmpeg"]["license"].startswith("GPL-"))
        bundle_errors = [e for e in vr.validate_tool_registry(shipped) if "bundleable" in e]
        self.assertEqual(bundle_errors, [])

    def test_main_reports_tool_registry_update_override_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            registry_path = root / "registry.json"
            schema_path = root / "schema.json"
            tool_registry_path = root / "tool-registry.json"
            # Minimal valid packages registry so only the tool-registry rule
            # decides the exit code.
            registry_path.write_text(
                json.dumps(
                    {
                        "registry_version": 2,
                        "packages": {
                            "ok-pkg": {
                                "version": "1.0.0",
                                "license": "MIT",
                                "verification": {
                                    "verified_version": "1.0.0",
                                    "build_status": {"macOS-arm64": "pass"},
                                },
                                "platforms": {"macOS": {}, "iOS": {}},
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            schema_path.write_text("{}", encoding="utf-8")
            tool_registry_path.write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "tools": {
                            "unupdatable": {
                                "display_name": "Unupdatable",
                                "managed_by_pulp": True,
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )

            out = io.StringIO()
            with module_attr(vr, "REGISTRY", registry_path), module_attr(
                vr, "SCHEMA", schema_path
            ), module_attr(vr, "TOOL_REGISTRY", tool_registry_path):
                with mock.patch.object(vr, "validate_schema", return_value=[]):
                    with argv(["validate_registry.py"]):
                        with contextlib.redirect_stdout(out):
                            rc = vr.main()

            text = out.getvalue()
            self.assertEqual(rc, 1)
            self.assertIn("Validating tool-registry.json (1 tools)", text)
            self.assertIn("Tool-registry update/override errors:", text)
            self.assertIn("unupdatable", text)


    def test_git_tag_pin_rejects_branches_and_abbreviated_commits(self) -> None:
        for moving in ("master", "main", "Main", "develop", "trunk", "HEAD", "refs/heads/release"):
            err = vr.git_tag_pin_error(moving)
            self.assertIsNotNone(err, moving)
            self.assertIn("branch", err)
        for short in ("1fb1f075", "1FB1F075", "abc1", "1fb1f075a5d66e85bfc8f488c3f3626840cb3a1"):
            err = vr.git_tag_pin_error(short)
            self.assertIsNotNone(err, short)
            self.assertIn("abbreviated", err)
        for bad in ("", "   ", None, 7, " v1.0"):
            self.assertIsNotNone(vr.git_tag_pin_error(bad), repr(bad))

    def test_git_tag_pin_accepts_release_tags_and_full_commits(self) -> None:
        for pinned in ("1.0.7", "v2.3.1", "release_1.1.0", "20240101",
                       "1fb1f075a5d66e85bfc8f488c3f3626840cb3a1d"):
            self.assertIsNone(vr.git_tag_pin_error(pinned), pinned)

    def test_git_tag_pin_handles_sha256_widths(self) -> None:
        # 13441-r7-f8: full SHA-1 and SHA-256 pins pass; every mixed-hex
        # length between them (and short of either) is an abbreviation.
        full_sha1 = "1fb1f075a5d66e85bfc8f488c3f3626840cb3a1d"
        full_sha256 = full_sha1 + "0123456789abcdef01234567"
        self.assertEqual(len(full_sha256), 64)
        for pinned in (full_sha1, full_sha256, "20240101", "1" * 50, "1.0.7"):
            self.assertIsNone(vr.git_tag_pin_error(pinned), pinned)
        for length in [*range(4, 40), *range(41, 64)]:
            err = vr.git_tag_pin_error(full_sha256[:length])
            self.assertIsNotNone(err, length)
            self.assertIn("abbreviated", err)
        for upper in (full_sha1.upper(), full_sha256.upper()):
            err = vr.git_tag_pin_error(upper)
            self.assertIsNotNone(err, upper)
            self.assertIn("not lowercase", err)

    def test_structural_validation_rejects_unpinned_fetch(self) -> None:
        def registry(tag: str) -> dict:
            return {
                "registry_version": 2,
                "packages": {
                    "pkg": {
                        "version": "1.0.0",
                        "fetch": {"method": "FetchContent",
                                  "git_repository": "https://example.com/pkg.git",
                                  "git_tag": tag},
                        "verification": {"verified_version": "1.0.0"},
                        "platforms": {"macOS": {}, "iOS": {}},
                    }
                },
            }

        errors, _ = vr.validate_structural(registry("master"))
        self.assertTrue(any("pkg" in e and "branch name" in e for e in errors), errors)
        errors, _ = vr.validate_structural(registry("1fb1f075"))
        self.assertTrue(any("pkg" in e and "abbreviated" in e for e in errors), errors)
        errors, _ = vr.validate_structural(registry("v1.0.0"))
        self.assertEqual(errors, [])

    def test_shipped_registry_pins_every_package(self) -> None:
        registry = json.loads((ROOT / "registry.json").read_text(encoding="utf-8"))
        packages = registry["packages"]
        self.assertGreater(len(packages), 0)
        unpinned = {slug: vr.git_tag_pin_error(pkg["fetch"]["git_tag"])
                    for slug, pkg in packages.items()
                    if vr.git_tag_pin_error(pkg["fetch"]["git_tag"])}
        self.assertEqual(unpinned, {})


class FreshnessCheckTests(unittest.TestCase):
    def test_extract_owner_repo_accepts_github_urls(self) -> None:
        self.assertEqual(
            fc.extract_owner_repo("https://github.com/acme/audio-lib.git"),
            ("acme", "audio-lib"),
        )
        self.assertEqual(
            fc.extract_owner_repo("https://github.com/acme/audio-lib/"),
            ("acme", "audio-lib"),
        )
        self.assertIsNone(fc.extract_owner_repo("https://example.com/acme/audio-lib"))
        self.assertIsNone(
            fc.extract_owner_repo("https://evil.example/github.com/acme/audio-lib")
        )
        self.assertIsNone(fc.extract_owner_repo("https://github.com/acme/audio-lib/extra"))
        self.assertIsNone(fc.extract_owner_repo("https://github.com/acme/.git"))
        self.assertIsNone(fc.extract_owner_repo("https://github.com/acme%2Fevil/audio-lib"))

    def test_run_gh_returns_json_or_none_for_failures(self) -> None:
        completed = SimpleNamespace(returncode=0, stdout='{"ok": true}')
        with mock.patch.object(fc.subprocess, "run", return_value=completed):
            self.assertEqual(fc.run_gh(["repos/acme/audio-lib"]), {"ok": True})

        failed = SimpleNamespace(returncode=1, stdout="")
        with mock.patch.object(fc.subprocess, "run", return_value=failed):
            self.assertIsNone(fc.run_gh(["repos/acme/audio-lib"]))

        bad_json = SimpleNamespace(returncode=0, stdout="not-json")
        with mock.patch.object(fc.subprocess, "run", return_value=bad_json):
            self.assertIsNone(fc.run_gh(["repos/acme/audio-lib"]))

        with mock.patch.object(fc.subprocess, "run", side_effect=subprocess.TimeoutExpired("gh", 30)):
            self.assertIsNone(fc.run_gh(["repos/acme/audio-lib"]))

    def test_check_package_records_metadata_version_and_license_issues(self) -> None:
        responses = {
            "repos/acme/audio-lib": {"archived": True, "pushed_at": "2026-04-01T00:00:00Z"},
            "repos/acme/audio-lib/releases?per_page=1": [{"tag_name": "v2.0.0"}],
            "repos/acme/audio-lib/license": {"license": {"spdx_id": "Apache-2.0"}},
        }

        with mock.patch.object(fc, "run_gh", side_effect=lambda args: responses[args[0]]):
            result = fc.check_package(
                "audio-lib",
                {
                    "version": "v1.0.0",
                    "license": "MIT",
                    "fetch": {"git_repository": "https://github.com/acme/audio-lib.git"},
                },
            )

        self.assertTrue(result.archived)
        self.assertEqual(result.last_commit_date, "2026-04-01")
        self.assertEqual(result.latest_version, "v2.0.0")
        self.assertTrue(result.license_changed)
        self.assertIn("Repository is archived", result.issues)
        self.assertTrue(any("Newer version available" in issue for issue in result.issues))
        self.assertTrue(any("License mismatch" in issue for issue in result.issues))

    def test_check_package_falls_back_to_tags_and_ignores_noassertion_license(self) -> None:
        responses = {
            "repos/acme/tagged": {"archived": False, "pushed_at": ""},
            "repos/acme/tagged/releases?per_page=1": [],
            "repos/acme/tagged/tags?per_page=1": [{"name": "v1.2.0"}],
            "repos/acme/tagged/license": {"license": {"spdx_id": "NOASSERTION"}},
        }

        with mock.patch.object(fc, "run_gh", side_effect=lambda args: responses[args[0]]):
            result = fc.check_package(
                "tagged",
                {
                    "version": "v1.0.0",
                    "license": "MIT",
                    "fetch": {"git_repository": "https://github.com/acme/tagged.git"},
                },
            )

        self.assertEqual(result.latest_version, "v1.2.0")
        self.assertIsNone(result.last_commit_date)
        self.assertFalse(result.license_changed)
        self.assertEqual(result.issues, ["Newer version available: v1.2.0 (pinned: v1.0.0)"])

    def test_check_package_handles_unparseable_and_unreachable_repositories(self) -> None:
        bad_url = fc.check_package(
            "bad-url",
            {"version": "1.0.0", "fetch": {"git_repository": "not-a-url"}},
        )
        self.assertIn("Cannot parse GitHub URL", bad_url.issues[0])

        with mock.patch.object(fc, "run_gh", return_value=None):
            unreachable = fc.check_package(
                "unreachable",
                {
                    "version": "1.0.0",
                    "fetch": {"git_repository": "https://github.com/acme/missing"},
                },
            )
        self.assertEqual(unreachable.issues, ["Cannot reach GitHub API"])

    def test_main_filters_packages_and_emits_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            registry_path = pathlib.Path(td) / "registry.json"
            registry_path.write_text(
                json.dumps(
                    {
                        "packages": {
                            "ok": {
                                "version": "1.0.0",
                                "fetch": {"git_repository": "https://github.com/acme/ok"},
                            }
                        }
                    }
                ),
                encoding="utf-8",
            )

            def fake_check(slug: str, pkg: dict):
                return fc.CheckResult(
                    package=slug,
                    pinned_version=pkg["version"],
                    latest_version=pkg["version"],
                    last_commit_date="2026-04-01",
                )

            out = io.StringIO()
            err = io.StringIO()
            with module_attr(fc, "REGISTRY", registry_path), mock.patch.object(fc, "check_package", fake_check):
                with argv(["freshness_check.py", "--package", "ok", "--format", "json"]):
                    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                        rc = fc.main()

            self.assertEqual(rc, 0)
            payload = json.loads(out.getvalue())
            self.assertEqual(payload[0]["package"], "ok")
            self.assertIn("Checking ok", err.getvalue())

            err = io.StringIO()
            with module_attr(fc, "REGISTRY", registry_path):
                with argv(["freshness_check.py", "--package", "missing"]):
                    with contextlib.redirect_stderr(err):
                        rc = fc.main()

            self.assertEqual(rc, 1)
            self.assertIn("not in registry", err.getvalue())

    def test_main_emits_markdown_and_text_issue_summaries(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            registry_path = pathlib.Path(td) / "registry.json"
            registry_path.write_text(
                json.dumps(
                    {
                        "packages": {
                            "ok": {"version": "1.0.0"},
                            "stale": {"version": "1.0.0"},
                        }
                    }
                ),
                encoding="utf-8",
            )

            def fake_check(slug: str, pkg: dict):
                if slug == "stale":
                    return fc.CheckResult(
                        package=slug,
                        pinned_version=pkg["version"],
                        latest_version="2.0.0",
                        last_commit_date="2026-04-02",
                        issues=["Newer version available"],
                    )
                return fc.CheckResult(
                    package=slug,
                    pinned_version=pkg["version"],
                    latest_version=pkg["version"],
                    last_commit_date="2026-04-01",
                )

            out = io.StringIO()
            err = io.StringIO()
            with module_attr(fc, "REGISTRY", registry_path), mock.patch.object(fc, "check_package", fake_check):
                with argv(["freshness_check.py", "--format", "markdown"]):
                    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                        rc = fc.main()

            self.assertEqual(rc, 1)
            self.assertIn("| Package | Pinned | Latest | Last Commit | Issues |", out.getvalue())
            self.assertIn("| stale | 1.0.0 | 2.0.0 | 2026-04-02 | Newer version available |", out.getvalue())
            self.assertIn("2 packages checked, 1 issues", err.getvalue())

            out = io.StringIO()
            with module_attr(fc, "REGISTRY", registry_path), mock.patch.object(fc, "check_package", fake_check):
                with argv(["freshness_check.py"]):
                    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                        rc = fc.main()

            self.assertEqual(rc, 1)
            text = out.getvalue()
            self.assertIn("ok", text)
            self.assertIn("OK", text)
            self.assertIn("stale", text)
            self.assertIn("ISSUES", text)
            self.assertIn("- Newer version available", text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
