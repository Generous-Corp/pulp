#!/usr/bin/env python3
"""Unit tests for tools/scripts/check_cli_mcp_parity.py."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
import pathlib
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


SCRIPT = pathlib.Path(__file__).parent / "check_cli_mcp_parity.py"
spec = importlib.util.spec_from_file_location("check_cli_mcp_parity", SCRIPT)
assert spec and spec.loader
parity = importlib.util.module_from_spec(spec)
sys.modules["check_cli_mcp_parity"] = parity
spec.loader.exec_module(parity)


@contextlib.contextmanager
def chdir(path: pathlib.Path):
    old = pathlib.Path.cwd()
    os.chdir(path)
    try:
        yield
    finally:
        os.chdir(old)


def make_repo(root: pathlib.Path) -> pathlib.Path:
    """Create a minimal Pulp-shaped fake repo skeleton."""
    root.mkdir(parents=True)
    (root / "core").mkdir()
    (root / "CMakeLists.txt").write_text("cmake_minimum_required(VERSION 3.24)\n")
    (root / "tools" / "cli").mkdir(parents=True)
    (root / "tools" / "mcp").mkdir(parents=True)
    (root / "tools" / "scripts").mkdir(parents=True)
    (root / "experimental" / "pulp-rs" / "src").mkdir(parents=True)
    return root


def write_cli(root: pathlib.Path, *commands: str, with_audit: bool = False) -> None:
    cli_path = root / "tools" / "cli" / "pulp_cli.cpp"
    body_lines = [f'    {{"{c}", "summary", handle_{c.replace("-", "_")}}},' for c in commands]
    body = "\n".join(body_lines)
    extra = ""
    if with_audit:
        extra = '\nif (command == "audit") return handle_audit(args);\n'
    cli_path.write_text(
        "static const Command commands[] = {\n"
        f"{body}\n"
        "};\n"
        f"{extra}"
    )


def write_rust_commands(root: pathlib.Path, body: str) -> None:
    rust_main = root / "experimental" / "pulp-rs" / "src" / "main.rs"
    rust_main.write_text(
        "#[derive(Subcommand, Debug)]\n"
        "enum Command {\n"
        f"{body}\n"
        "}\n",
        encoding="utf-8",
    )


def write_mcp(root: pathlib.Path, *tool_names: str) -> None:
    mcp_path = root / "tools" / "mcp" / "pulp_mcp.cpp"
    body = ",\n".join(
        f'{{"name":"{name}","description":"x","inputSchema":{{}}}}' for name in tool_names
    )
    mcp_path.write_text(
        "static std::string tools_list_json() {\n"
        f'    return R"JSON({{"tools":[{body}]}})JSON";\n'
        "}\n"
    )


def write_baseline(root: pathlib.Path, cli_only: dict, mcp_only: dict) -> pathlib.Path:
    bl = root / "tools" / "scripts" / "cli_mcp_parity_baseline.json"
    bl.write_text(
        json.dumps({"cli_only": cli_only, "mcp_only": mcp_only}, indent=2)
    )
    return bl


def make_diff(**overrides) -> parity.Diff:
    defaults = {
        "cli_commands": {"build"},
        "mcp_tools": {"pulp_build"},
        "new_cli_only": set(),
        "new_mcp_only": set(),
        "accepted_cli_only": set(),
        "accepted_mcp_only": set(),
        "stale_cli_only_baseline": set(),
        "stale_mcp_only_baseline": set(),
    }
    defaults.update(overrides)
    return parity.Diff(**defaults)


# ── Tests ───────────────────────────────────────────────────────────────


class FindRepoRoot(unittest.TestCase):
    def test_walks_up_to_find_pulp_repo(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            found = parity.find_repo_root(root / "tools" / "cli")
            self.assertIsNotNone(found)
            # macOS resolves /var → /private/var; compare resolved paths.
            self.assertEqual(found.resolve(), root.resolve())

    def test_returns_none_outside_repo(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.assertIsNone(parity.find_repo_root(pathlib.Path(td)))


class CliExtractor(unittest.TestCase):
    def test_extracts_table_commands(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", "test", "ship")
            self.assertEqual(
                parity.extract_cli_commands(root / "tools" / "cli" / "pulp_cli.cpp"),
                {"build", "test", "ship"},
            )

    def test_extracts_manual_dispatch_commands(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", with_audit=True)
            self.assertEqual(
                parity.extract_cli_commands(root / "tools" / "cli" / "pulp_cli.cpp"),
                {"build", "audit"},
            )

    def test_extracts_script_and_binary_command_tables(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            cli_path = root / "tools" / "cli" / "pulp_cli.cpp"
            cli_path.write_text(
                "static const Command commands[] = {\n"
                '    {"build", "x", h_build},\n'
                "};\n"
                "static const ScriptCommand script_commands[] = {\n"
                '    {"loop", "x", h_loop},\n'
                "};\n"
                "static const BinaryCommand binary_commands[] = {\n"
                '    {"mcp", "x", h_mcp},\n'
                "};\n"
            )

            self.assertEqual(
                parity.extract_cli_commands(cli_path),
                {"build", "loop", "mcp"},
            )

    def test_skips_hidden_aliases(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            cli_path = root / "tools" / "cli" / "pulp_cli.cpp"
            cli_path.write_text(
                "static const Command commands[] = {\n"
                '    {"build", "x", h_build},\n'
                "};\n"
                'if (command == "add-component") return foo();\n'
                'if (command == "install") return bar();\n'
            )
            self.assertEqual(
                parity.extract_cli_commands(cli_path),
                {"build"},
            )

    def test_returns_empty_for_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(
                parity.extract_cli_commands(pathlib.Path(td) / "missing.cpp"),
                set(),
            )

    def test_extracts_rust_frontend_commands(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_rust_commands(
                root,
                """
    Help,
    CiLocal(PkgTailArgs),
    #[command(name = "motion")]
    Motion(PkgTailArgs),
    Identity(PkgTailArgs),
                """,
            )

            self.assertEqual(
                parity.extract_rust_commands(root / "experimental" / "pulp-rs" / "src" / "main.rs"),
                {"help", "ci-local", "motion", "identity"},
            )

    def test_repo_command_inventory_unions_cpp_and_rust(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build")
            write_rust_commands(root, "    Help,\n    Identity(PkgTailArgs),")

            self.assertEqual(
                parity.extract_repo_cli_commands(root),
                {"build", "help", "identity"},
            )


class McpExtractor(unittest.TestCase):
    def test_extracts_tool_names(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_mcp(root, "pulp_build", "pulp_test", "pulp_inspect_dom")
            self.assertEqual(
                parity.extract_mcp_tools(root / "tools" / "mcp" / "pulp_mcp.cpp"),
                {"pulp_build", "pulp_test", "pulp_inspect_dom"},
            )

    def test_extract_mcp_tools_ignores_non_pulp_names(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            mcp_path = root / "tools" / "mcp" / "pulp_mcp.cpp"
            mcp_path.write_text(
                '"name":"pulp_build"\n'
                '"name":"other_tool"\n'
                '"name":"pulp_test"\n'
            )

            self.assertEqual(
                parity.extract_mcp_tools(mcp_path),
                {"pulp_build", "pulp_test"},
            )

    def test_extracts_manifest_generated_timeline_tools(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_mcp(root, "pulp_build")
            artifact = root / "core" / "timeline" / "schema"
            artifact.mkdir(parents=True)
            (artifact / "timeline_mcp_tools.json").write_text(
                json.dumps(
                    {
                        "tools": [
                            {"name": "pulp_timeline_validate"},
                            {"name": "other_tool"},
                        ]
                    }
                )
            )
            self.assertEqual(
                parity.extract_mcp_tools(root / "tools" / "mcp" / "pulp_mcp.cpp"),
                {"pulp_build", "pulp_timeline_validate"},
            )

    def test_returns_empty_for_missing_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(
                parity.extract_mcp_tools(pathlib.Path(td) / "missing.cpp"),
                set(),
            )


class NameMapping(unittest.TestCase):
    def test_cli_to_mcp_hyphenates(self) -> None:
        self.assertEqual(parity.cli_to_mcp_name("import-design"), "pulp_import_design")
        self.assertEqual(parity.cli_to_mcp_name("build"), "pulp_build")

    def test_mcp_to_cli_underscores(self) -> None:
        self.assertEqual(parity.mcp_to_cli_name("pulp_import_design"), "import-design")
        self.assertEqual(parity.mcp_to_cli_name("pulp_build"), "build")
        # Defensive: non-prefixed names pass through.
        self.assertEqual(parity.mcp_to_cli_name("foo"), "foo")


class BaselineLoader(unittest.TestCase):
    def test_missing_baseline_yields_empty(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            self.assertEqual(
                parity.load_baseline(pathlib.Path(td) / "x.json").cli_only, {}
            )

    def test_malformed_baseline_raises(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "bad.json"
            p.write_text("[]")
            with self.assertRaises(ValueError):
                parity.load_baseline(p)

    def test_non_object_baseline_sections_raise(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "bad.json"
            for payload in (
                {"cli_only": ["ship"], "mcp_only": {}},
                {"cli_only": {}, "mcp_only": ["pulp_ship"]},
            ):
                with self.subTest(payload=payload):
                    p.write_text(json.dumps(payload), encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, "cli_only/mcp_only"):
                        parity.load_baseline(p)

    def test_missing_baseline_sections_default_to_empty(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "baseline.json"
            p.write_text("{}", encoding="utf-8")

            baseline = parity.load_baseline(p)

        self.assertEqual(baseline.cli_only, {})
        self.assertEqual(baseline.mcp_only, {})


class DiffComputation(unittest.TestCase):
    def test_clean_when_each_cli_has_corresponding_mcp(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build", "test"},
            mcp_tools={"pulp_build", "pulp_test"},
            baseline=parity.Baseline(),
        )
        self.assertEqual(diff.new_cli_only, set())
        self.assertEqual(diff.new_mcp_only, set())

    def test_unbaselined_cli_command_flagged_as_new_gap(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build", "ship"},
            mcp_tools={"pulp_build"},
            baseline=parity.Baseline(),
        )
        self.assertEqual(diff.new_cli_only, {"ship"})

    def test_baselined_cli_command_accepted_silently(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build", "ship"},
            mcp_tools={"pulp_build"},
            baseline=parity.Baseline(cli_only={"ship": "trivial via Bash"}),
        )
        self.assertEqual(diff.new_cli_only, set())
        self.assertEqual(diff.accepted_cli_only, {"ship"})

    def test_unbaselined_mcp_only_tool_warns_but_is_not_a_failure(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build"},
            mcp_tools={"pulp_build", "pulp_inspect_dom"},
            baseline=parity.Baseline(),
        )
        self.assertEqual(diff.new_cli_only, set())
        self.assertEqual(diff.new_mcp_only, {"pulp_inspect_dom"})

    def test_stale_baseline_entries_are_reported(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build"},
            mcp_tools={"pulp_build"},
            baseline=parity.Baseline(cli_only={"ship": "ships gone"}),
        )
        self.assertEqual(diff.stale_cli_only_baseline, {"ship"})

    def test_package_manager_commands_are_excluded_from_parity_surface(self) -> None:
        # `remove`, `list`, `search`, etc. are package-manager commands;
        # they should not count as gaps even with no MCP exposure and no
        # baseline entry.
        diff = parity.compute_diff(
            cli_commands={"build", "remove", "list", "search", "update", "suggest", "target"},
            mcp_tools={"pulp_build"},
            baseline=parity.Baseline(),
        )
        self.assertEqual(diff.new_cli_only, set())

    def test_help_is_excluded_from_parity_surface(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build", "help"},
            mcp_tools={"pulp_build"},
            baseline=parity.Baseline(),
        )
        self.assertEqual(diff.new_cli_only, set())

    def test_mcp_only_baseline_accepts_and_stales_entries(self) -> None:
        diff = parity.compute_diff(
            cli_commands={"build"},
            mcp_tools={"pulp_build", "pulp_inspect_dom"},
            baseline=parity.Baseline(mcp_only={
                "pulp_inspect_dom": "inspector-only",
                "pulp_old_tool": "removed",
            }),
        )

        self.assertEqual(diff.new_mcp_only, set())
        self.assertEqual(diff.accepted_mcp_only, {"pulp_inspect_dom"})
        self.assertEqual(diff.stale_mcp_only_baseline, {"pulp_old_tool"})


class RenderTextTests(unittest.TestCase):
    def test_render_text_colorizes_failure_warning_and_stale_sections(self) -> None:
        diff = make_diff(
            cli_commands={"build", "ship"},
            mcp_tools={"pulp_build", "pulp_inspect_dom"},
            new_cli_only={"ship"},
            new_mcp_only={"pulp_inspect_dom"},
            stale_cli_only_baseline={"old-cli"},
            stale_mcp_only_baseline={"pulp_old"},
        )

        rendered = parity.render_text(diff, color=True, mode="report")

        self.assertIn("\033[31m", rendered)
        self.assertIn("expected MCP tool: pulp_ship", rendered)
        self.assertIn("MCP tool(s) without CLI", rendered)
        self.assertIn("cli_only.old-cli", rendered)
        self.assertIn("mcp_only.pulp_old", rendered)
        self.assertIn("FAIL: new CLI", rendered)

    def test_render_text_hint_mode_explains_non_blocking_gap(self) -> None:
        rendered = parity.render_text(
            make_diff(new_cli_only={"ship"}, cli_commands={"ship"}, mcp_tools=set()),
            color=False,
            mode="hint",
        )

        self.assertIn("HINT: new CLI", rendered)
        self.assertNotIn("\033[", rendered)

    def test_color_helper_can_be_disabled(self) -> None:
        self.assertEqual(parity._color("32", "OK", enabled=False), "OK")
        self.assertEqual(parity._color("32", "OK", enabled=True), "\033[32mOK\033[0m")


class MainExitCodes(unittest.TestCase):
    def setUp(self) -> None:
        coverage = mock.patch.object(parity, "check_offline_abilities", return_value=[])
        coverage.start()
        self.addCleanup(coverage.stop)

    def _run(self, root: pathlib.Path, *cli_args: str) -> tuple[int, str, str]:
        out = io.StringIO()
        err = io.StringIO()
        argv = [
            "--no-color",
            "--repo-root",
            str(root),
            *cli_args,
        ]
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = parity.main(argv)
        return rc, out.getvalue(), err.getvalue()

    def test_report_mode_passes_when_clean(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build")
            write_mcp(root, "pulp_build")
            write_baseline(root, {}, {})
            rc, out, _ = self._run(root, "--mode=report")
            self.assertEqual(rc, 0)
            self.assertIn("OK: parity check clean.", out)

    def test_report_mode_fails_on_new_cli_gap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", "ship")
            write_mcp(root, "pulp_build")
            write_baseline(root, {}, {})
            rc, out, _ = self._run(root, "--mode=report")
            self.assertEqual(rc, 1)
            self.assertIn("ship", out)
            self.assertIn("FAIL", out)

    def test_report_mode_sees_unbaselined_rust_only_command(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build")
            write_rust_commands(root, "    Help,\n    Identity(PkgTailArgs),")
            write_mcp(root, "pulp_build")
            write_baseline(root, {"help": "fixture help"}, {})
            rc, out, _ = self._run(root, "--mode=report")
            self.assertEqual(rc, 1)
            self.assertIn("identity", out)
            self.assertIn("FAIL", out)

    def test_report_mode_passes_with_baselined_gap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", "ship")
            write_mcp(root, "pulp_build")
            write_baseline(root, {"ship": "intentional"}, {})
            rc, out, _ = self._run(root, "--mode=report")
            self.assertEqual(rc, 0)
            self.assertIn("OK", out)

    def test_hint_mode_returns_zero_even_on_gap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", "ship")
            write_mcp(root, "pulp_build")
            write_baseline(root, {}, {})
            rc, out, _ = self._run(root, "--mode=hint")
            self.assertEqual(rc, 0)
            self.assertIn("HINT", out)
            self.assertIn("ship", out)

    def test_json_mode_emits_machine_readable_payload(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "build", "ship")
            write_mcp(root, "pulp_build")
            write_baseline(root, {"ship": "intentional"}, {})
            rc, out, _ = self._run(root, "--mode=report", "--json")
            self.assertEqual(rc, 0)
            payload = json.loads(out)
            self.assertEqual(payload["mode"], "report")
            self.assertEqual(payload["cli_commands"], ["build", "ship"])
            self.assertEqual(payload["mcp_tools"], ["pulp_build"])
            self.assertEqual(payload["accepted_cli_only"], ["ship"])
            self.assertEqual(payload["new_cli_only"], [])

    def test_main_uses_source_and_baseline_overrides(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            cli = root / "custom_cli.cpp"
            mcp = root / "custom_mcp.cpp"
            cli.write_text('static const Command commands[] = {\n    {"ship", "x", h},\n};\n')
            mcp.write_text('return R"JSON({"tools":[]})JSON";\n')
            baseline = root / "custom_baseline.json"
            baseline.write_text(json.dumps({"cli_only": {"ship": "manual"}, "mcp_only": {}}))

            rc, out, _ = self._run(
                root,
                "--mode=report",
                "--cli-source", str(cli),
                "--mcp-source", str(mcp),
                "--baseline", str(baseline),
            )

        self.assertEqual(rc, 0)
        self.assertIn("allow-list covers 1", out)

    def test_script_entrypoint_propagates_main_status(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = make_repo(pathlib.Path(td) / "repo")
            write_cli(root, "ship")
            write_mcp(root)
            write_baseline(root, {}, {})
            with mock.patch.object(
                sys,
                "argv",
                [str(SCRIPT), "--repo-root", str(root), "--mode=report", "--no-color"],
            ), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as cm:
                    runpy.run_path(str(SCRIPT), run_name="__main__")

        self.assertEqual(cm.exception.code, 1)

    def test_no_repo_root_returns_one(self) -> None:
        with tempfile.TemporaryDirectory() as td, chdir(pathlib.Path(td)):
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                rc = parity.main(["--mode=report"])
            self.assertEqual(rc, 1)
            self.assertIn("not in a Pulp project", err.getvalue())


class OfflineAbilityCoverage(unittest.TestCase):
    PAGE = "audio/render.yaml"
    ROW = ("audio render", "tools/cli/cmd_audio_render.cpp", "docs/reference/cli.md", ("pulp_audio_render", None))
    def make_ability_repo(self, root: pathlib.Path) -> pathlib.Path:
        root = make_repo(root)
        (root / "docs" / "status").mkdir(parents=True)
        (root / "docs" / "status" / "cli-commands.yaml").write_text(
            "commands:\n  - name: audio\n    subcommands:\n      - name: render\n      - name: render --plugin\n",
        encoding="utf-8")
        (root / "docs" / "reference").mkdir(parents=True)
        (root / "docs" / "reference" / "cli.md").write_text(
            "Usage: pulp audio render --plugin My.clap --out out.wav --duration-ms 500\n",
        encoding="utf-8")
        (root / "docs" / "abilities" / "audio").mkdir(parents=True)
        (root / "tools" / "cli" / "pulp_cli.cpp").write_text(
            'static const Command commands[] = {\n'
            '    {"audio", "summary", cmd_audio},\n'
            '};\n'
            'for (int i = 0; i < command_count; ++i) {\n'
            '    if (command == commands[i].name)\n'
            '        return commands[i].handler(args);\n'
            '}\n',
        encoding="utf-8")
        (root / "tools" / "cli" / "cmd_audio.cpp").write_text(
            'if (args[0] == "render") {\n'
            '    return cmd_audio_render({args.begin() + 1, args.end()});\n'
            '}\n',
        encoding="utf-8")
        (root / "tools" / "cli" / "cmd_audio_render.cpp").write_text(
            "Usage: pulp audio render --plugin <bundle>\n",
        encoding="utf-8")
        (root / "tools" / "mcp" / "pulp_mcp.cpp").write_text(
            'std::string pulp_mcp::server::tools_list_json() {\n'
            '    out += R"JSON({"name":"pulp_audio_render","inputSchema":{"type":"object"}},)JSON";\n'
            '}\n'
            'else if (name == "pulp_audio_render")\n'
            '    result = handle_audio_render(args_json);\n',
        encoding="utf-8")
        (root / "tools" / "mcp" / "mcp_audio_tools.cpp").write_text(
            'std::string handle_audio_render(const std::string& params_json) { return "{}"; }\n',
        encoding="utf-8")
        write_baseline(root, {"audio": "parent command"}, {"pulp_audio_render": "sub-tool"})
        (root / "docs" / "abilities" / "audio" / "render.yaml").write_text(json.dumps({
            "id": "audio.render-plugin-file",
            "summary": "Offline render",
            "intents": ["render a plug-in"],
            "command": "audio render",
            "example": "pulp audio render --plugin My.clap --out out.wav --duration-ms 500",
            "help": {"path": "tools/cli/cmd_audio_render.cpp", "marker": "Usage: pulp audio render"},
            "reference": {"path": "docs/reference/cli.md", "marker": "pulp audio render"},
            "mcp": {"tool": "pulp_audio_render", "scope": "Offline file render"},
            "control": {"operation_id": None, "reason": "No live instance"},
        }), encoding="utf-8")
        return root

    def test_missing_description_fails_with_present_command(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
        ):
            repo = self.make_ability_repo(pathlib.Path(td) / "repo")
            self.assertEqual(parity.check_offline_abilities(repo), [])
            (repo / "docs" / "abilities" / "audio" / "render.yaml").unlink()
            self.assertIn(
                "missing ability description: audio/render.yaml",
                parity.check_offline_abilities(repo),
            )
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = parity.main(["--mode=report", "--repo-root", str(repo), "--no-color"])
            self.assertEqual(rc, 1)
            self.assertIn("FAIL: offline ability coverage incomplete.", out.getvalue())

    def test_missing_listing_and_control_ruling_fail(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
        ):
            repo = self.make_ability_repo(pathlib.Path(td) / "repo")
            (repo / "tools" / "mcp" / "pulp_mcp.cpp").write_text(
                '{"name":"pulp_audio_render"}\n',
            encoding="utf-8")
            ability_path = repo / "docs" / "abilities" / "audio" / "render.yaml"
            ability = json.loads(ability_path.read_text(encoding="utf-8"))
            ability["control"]["reason"] = ""
            ability_path.write_text(json.dumps(ability), encoding="utf-8")
            errors = parity.check_offline_abilities(repo)
            self.assertTrue(any("MCP tools/list descriptor missing" in error for error in errors))
            self.assertTrue(any("missing control ruling" in error for error in errors))
            ability["control"] = {"operation_id": "dev.pulp.render/offline@1"}
            ability_path.write_text(json.dumps(ability), encoding="utf-8")
            self.assertTrue(any(
                "offline file command cannot claim live control" in error
                for error in parity.check_offline_abilities(repo)
            ))

    def test_empty_extractors_and_selected_cli_source_fail(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
        ):
            repo = self.make_ability_repo(pathlib.Path(td) / "repo")
            entry = repo / "tools" / "cli" / "pulp_cli.cpp"
            entry.write_text("static const Command commands[] = {\n};\n", encoding="utf-8")
            errors = parity.check_offline_abilities(repo)
            self.assertIn("CLI registration inventory is empty", errors)
            self.assertIn("inventory command has no CLI registration: audio", errors)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = parity.main(["--mode=report", "--repo-root", str(repo),
                                  "--cli-source", os.devnull, "--no-color"])
            self.assertEqual(rc, 1)
            self.assertIn("selected CLI source missing or empty", out.getvalue())

    def test_full_inventory_missing_empty_and_incomplete_fail(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
        ):
            repo = self.make_ability_repo(pathlib.Path(td) / "repo")
            inventory = repo / "docs" / "status" / "cli-commands.yaml"
            inventory.unlink()
            self.assertIn("CLI inventory is missing or empty", parity.check_offline_abilities(repo))
            inventory.write_text("commands: []\n", encoding="utf-8")
            self.assertIn("CLI inventory is missing or empty", parity.check_offline_abilities(repo))
            inventory.write_text("commands:\n  - name: audio\n", encoding="utf-8")
            self.assertIn(
                "audio/render.yaml: command missing from CLI inventory: audio render",
                parity.check_offline_abilities(repo),
            )
            inventory.write_text("commands:\n  - name: graph\n", encoding="utf-8")
            self.assertIn(
                "CLI command missing from full inventory: audio",
                parity.check_offline_abilities(repo),
            )

    def test_absent_reference_and_help_do_not_bypass_coverage(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = make_repo(pathlib.Path(td) / "repo")
            errors = parity.check_offline_abilities(repo)
            self.assertIn("CLI inventory is missing or empty", errors)
            self.assertIn("missing ability description: audio/render.yaml", errors)

    def test_graph_child_must_be_a_cli_operation(self) -> None:
        with tempfile.TemporaryDirectory() as td, mock.patch.object(
            parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
        ):
            repo = self.make_ability_repo(pathlib.Path(td) / "repo")
            (repo / "tools/cli/cmd_graph.cpp").write_text(
                (SCRIPT.parents[2] / "tools/cli/cmd_graph.cpp").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (repo / "docs/status/cli-commands.yaml").write_text(
                "commands:\n  - name: graph\n    args:\n      - name: operation\n",
                encoding="utf-8",
            )
            path = repo / "docs/abilities/audio/render.yaml"
            ability = json.loads(path.read_text(encoding="utf-8"))
            for child in ("catalog", "render", "unknown", ""):
                with self.subTest(child=child):
                    command = f"graph {child}".rstrip()
                    ability["command"] = command
                    ability["example"] = f"pulp {command} --json"
                    (repo / "docs/reference/cli.md").write_text(
                        ability["example"], encoding="utf-8",
                    )
                    ability["reference"]["marker"] = ability["example"]
                    path.write_text(json.dumps(ability), encoding="utf-8")
                    with mock.patch.dict(parity.OFFLINE_ABILITIES, {self.PAGE: (command, *self.ROW[1:])}):
                        errors = parity.check_offline_abilities(repo, {"graph"})
                    if child in {"catalog", "render"}:
                        self.assertEqual(errors, [])
                        if child == "catalog":
                            graph = repo / "tools/cli/cmd_graph.cpp"
                            source = graph.read_text(encoding="utf-8")
                            line = next(line for line in source.splitlines() if 'op == "catalog"' in line)
                            graph.write_text(source.replace(line, "/*\n" + line + "\n*/"), encoding="utf-8")
                            with mock.patch.dict(parity.OFFLINE_ABILITIES, {self.PAGE: (command, *self.ROW[1:])}):
                                self.assertIn(f"{self.PAGE}: command missing from CLI inventory: {command}",
                                              parity.check_offline_abilities(repo, {"graph"}))
                            graph.write_text(source, encoding="utf-8")
                    else:
                        self.assertIn(
                            f"audio/render.yaml: command missing from CLI inventory: {command}",
                            errors,
                        )

    def test_ability_evidence_mutations(self) -> None:
        cases = [
            ("help.marker", "", "help.marker must be a non-blank string"),
            ("reference.marker", "", "reference.marker must be a non-blank string"),
            ("id", True, "ability.id must be a non-blank string"),
            ("mcp.scope", 1, "mcp.scope must be a non-blank string"),
            ("intents", "render", "ability.intents must be a non-empty list of non-blank strings"),
            ("mcp", {}, "mcp.tool must be a non-blank string"),
            ("mcp_reason", " ", "ability.mcp_reason must be a non-blank string"),
            ("mcp.operation", None, "mcp.operation has no schema enum: pulp_audio_render"),
            ("control.operation_id", False, "offline file command cannot claim live control (expected null)"),
            ("help.extra", 1, "unknown help fields: extra"),
            ("command", "audio render --plugin", "ability.command must be audio render"),
            ("help.path", "tools/cli/../../docs/reference/cli.md", "help source missing or outside tools/cli"),
            ("help.path", "tools/cli/link.cpp", "help source missing or outside tools/cli"),
            ("reference.path", "docs/abilities/audio/render.yaml", "reference source missing or outside docs/reference"),
            ("mcp.operation", ..., "mcp.operation must be a non-blank string"),
            ("mcp.operation", "", "mcp.operation must be a non-blank string"),
            ("mcp.operation", "other", "mcp.operation must be render"),
        ]
        for key, value, error in cases:
            if os.name == "nt" and value == "tools/cli/link.cpp":
                continue
            with self.subTest(key=key, value=value), tempfile.TemporaryDirectory() as td:
                repo = self.make_ability_repo(pathlib.Path(td) / "repo")
                path = repo / "docs/abilities" / self.PAGE
                ability = json.loads(path.read_text(encoding="utf-8"))
                if key == "help.path" and value == "tools/cli/link.cpp":
                    (repo / value).symlink_to("../../docs/reference/cli.md")
                mcp = repo / "tools/mcp/pulp_mcp.cpp"
                row = self.ROW
                if key == "mcp_reason":
                    row = (*row[:3], None)
                    ability.update(mcp=None, mcp_reason="CLI-only")
                elif key == "mcp.operation" and value is not None:
                    row = (*row[:3], ("pulp_audio_render", "render"))
                    ability["mcp"]["operation"] = "render"
                    mcp.write_text(mcp.read_text(encoding="utf-8").replace('"type":"object"', '"type":"object","properties":'
                        '{"operation":{"enum":["render","other"]}}'), encoding="utf-8")
                with mock.patch.object(parity, "OFFLINE_ABILITIES", {self.PAGE: row}):
                    path.write_text(json.dumps(ability), encoding="utf-8")
                    self.assertEqual(parity.check_offline_abilities(repo), [])
                    parent, _, field = key.rpartition(".")
                    target = ability[parent] if parent else ability
                    if value is ...:
                        del target[field]
                    else:
                        target[field] = value
                    path.write_text(json.dumps(ability), encoding="utf-8")
                    self.assertIn(error, "\n".join(parity.check_offline_abilities(repo)))

    def test_ability_source_mutations(self) -> None:
        for relative, before, after, error in (
            ("docs/abilities/audio/render.yaml", '{"id":', '{"id":"shadowed","id":', "duplicate JSON key: id"),
            (self.ROW[1], "Usage:", "// Usage:", "CLI help marker missing"),
            ("tools/mcp/pulp_mcp.cpp", "    out +=", "    // out +=", "descriptor missing"),
            ("tools/mcp/pulp_mcp.cpp", "    out +=", "}\n{\n    out +=", "descriptor missing"),
            ("tools/mcp/pulp_mcp.cpp", "    out +=", '    out += R"JSON({"name":"pulp_audio_render"},)JSON";\n    out +=', "descriptor ambiguous"),
            ("tools/mcp/pulp_mcp.cpp", "    out +=", "/*\n    out +=", "descriptor missing"),
            ("tools/mcp/pulp_mcp.cpp", '"type":"object"', '"type":"object","type":"object"', "duplicate JSON key: type"),
            ("tools/mcp/pulp_mcp.cpp", '"type":"object"', '"type":"object","properties":{"operation":{"enum":null}}', "invalid MCP operation enum"),
            ("tools/cli/pulp_cli.cpp", '    {"audio"', '/*\n    {"audio"', "inventory command has no CLI registration: audio"),
            ("docs/status/cli-commands.yaml", "    subcommands:", "    # subcommands:", "command missing from CLI inventory"),
            ("docs/status/cli-commands.yaml", "  - name: audio\n", "  - name: audio\n  - name: audio\n", "duplicate CLI inventory command"),
        ):
            with self.subTest(relative=relative, after=after), tempfile.TemporaryDirectory() as td, mock.patch.object(
                parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
            ):
                repo = self.make_ability_repo(pathlib.Path(td) / "repo")
                self.assertEqual(parity.check_offline_abilities(repo), [])
                path = repo / relative
                source = path.read_text(encoding="utf-8").replace(before, after, 1)
                if after.startswith("/*"):
                    source = source.replace("\n}", "\n*/\n}", 1)
                path.write_text(source, encoding="utf-8")
                self.assertIn(error, "\n".join(parity.check_offline_abilities(repo)))

    def test_windows_page_name(self) -> None:
        self.assertEqual(parity.ability_page_name(pathlib.PureWindowsPath(self.PAGE)), self.PAGE)

    def test_unexpected_ability_page_fails(self) -> None:
        for name, contents in (("audio/other.yaml", '{"command":"audio unknown"}'), ("audio/other.yaml", ""),
                               ("root.yaml", ""), ("audio/deep/nested.yaml", ""), ("audio/extra.yml", "")):
            with self.subTest(name=name, contents=contents), tempfile.TemporaryDirectory() as td, mock.patch.object(
                parity, "OFFLINE_ABILITIES", {self.PAGE: self.ROW}
            ):
                repo = self.make_ability_repo(pathlib.Path(td) / "repo")
                self.assertEqual(parity.check_offline_abilities(repo), [])
                page = repo / "docs/abilities" / name
                page.parent.mkdir(parents=True, exist_ok=True)
                page.write_text(contents, encoding="utf-8")
                self.assertIn(f"unexpected ability description: {name}", parity.check_offline_abilities(repo))


class IntegrationAgainstRealRepo(unittest.TestCase):
    """Smoke test against the real Pulp repo: today's baseline must keep
    the gate green. If this test ever fails locally, either a new CLI
    command landed without an MCP tool or the baseline drifted."""

    def test_real_repo_passes_report_mode(self) -> None:
        repo = parity.find_repo_root(pathlib.Path(__file__).parent)
        if repo is None:
            self.skipTest("not in a Pulp checkout")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = parity.main(["--mode=report", "--no-color", "--repo-root", str(repo)])
        self.assertEqual(rc, 0, f"parity check failed:\n{out.getvalue()}")


@unittest.skipIf(os.name == "nt", "source stub executables use POSIX shebangs")
class RuntimeGraphRenderControls(unittest.TestCase):
    def test_cli_and_mcp_render_removals_fail_independently(self) -> None:
        runtime = SCRIPT.parents[2] / "test" / "controls_runtime_reachability.py"
        with tempfile.TemporaryDirectory() as td:
            folder = pathlib.Path(td)
            cli = folder / "build" / "tools" / "cli" / "pulp-cpp"
            cli.parent.mkdir(parents=True)
            cli.write_text('''#!/usr/bin/env python3
import json, os, sys
args = sys.argv[1:]
fault = os.getenv("CONTROLS_RENDER_FAULT", "")
if args[:2] == ["audio", "render"]:
    print("pulp audio render — offline scenario render"); sys.exit(0)
if args[:3] == ["audio", "validate", "doctor"]:
    print(json.dumps({"integrated_lufs": None})); sys.exit(2)
if args[:2] == ["graph", "catalog"]:
    print(json.dumps({"nodes": []})); sys.exit(0)
if args[:2] == ["graph", "render"]:
    with open(args[2], encoding="utf-8") as stream:
        graph = json.load(stream)
    assert any(node["type"] == "audio_in" for node in graph["nodes"])
    assert "--input" not in args
    if fault == "cli_render_removed":
        print("Usage: pulp graph <catalog|render> ..."); sys.exit(2)
    print(json.dumps({"code": "missing_input"})); sys.exit(2)
if args[:3] == ["music", "drum", "hit"]:
    print("pulp music drum hit"); sys.exit(0)
if args[:3] == ["music", "rules", "check"]:
    print(json.dumps({"code": "file_unreadable"})); sys.exit(1)
print("unknown command"); sys.exit(2)
''', encoding="utf-8")
            mcp = folder / "build" / "tools" / "mcp" / "pulp-mcp"
            mcp.parent.mkdir(parents=True)
            mcp.write_text('''#!/usr/bin/env python3
import json, os, pathlib, subprocess, sys
fault = os.getenv("CONTROLS_RENDER_FAULT", "")
child = pathlib.Path(os.environ["PULP_BUILD_DIR"]) / "tools/cli/pulp-cpp"
for line in sys.stdin:
    request = json.loads(line)
    ident = request["id"]
    if ident == 1:
        payload = {"tools": [{"name": name} for name in
                   ("pulp_audio_render", "pulp_audio_validate", "pulp_graph")]}
    else:
        if ident == 2: text, is_error = "Error: plugin is required", False
        elif ident == 3: text, is_error = "loudness unavailable", False
        else:
            operation = request["params"]["arguments"]["operation"]
            if operation == "render" and fault == "mcp_render_removed":
                text, is_error = "Error: operation is not available through the read-only MCP surface", True
            else:
                path = request["params"]["arguments"].get("path", "")
                call = subprocess.run([str(child), "graph", operation, path, "--json"],
                                      capture_output=True, text=True, encoding="utf-8", check=False)
                text, is_error = call.stdout.strip(), call.returncode != 0
        payload = {"content": [{"type": "text", "text": text}], "isError": is_error}
    print(json.dumps({"id": ident, "result": payload}), flush=True)
''', encoding="utf-8")
            cli.chmod(0o755)
            mcp.chmod(0o755)
            command = [sys.executable, str(runtime), "--cli", str(cli), "--mcp", str(mcp),
                       "--root", str(SCRIPT.parents[2])]
            for fault, expected_exit, diagnostic in (
                ("", 0, "controls reachability:"),
                ("cli_render_removed", 1, "graph render"),
                ("mcp_render_removed", 1, "MCP graph render route"),
            ):
                with self.subTest(fault=fault):
                    result = subprocess.run(
                        command, env={**os.environ, "CONTROLS_RENDER_FAULT": fault},
                        capture_output=True, text=True, encoding="utf-8", timeout=30,
                        check=False,
                    )
                    self.assertEqual(result.returncode, expected_exit,
                                     result.stdout + result.stderr)
                    self.assertIn(diagnostic, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
