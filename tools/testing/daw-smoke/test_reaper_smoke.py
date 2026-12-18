#!/usr/bin/env python3
"""Unit tests for the sequence-loop-seek scraper + mode dispatch in reaper_smoke.py.

These test the parseable half of the harness with NO REAPER and NO plugin: they
feed synthetic REAPER stdout (the plugin's per-block transport markers) to the
pure `analyze_seq_loop_log` scraper and assert the PASS / FAIL / INCONCLUSIVE
verdict, and they exercise argument parsing / mode dispatch / the new lua's
structure. The end-to-end proof (loop + seek driven in a real REAPER against a
plugin that actually embeds a sequence) is gated behind REAPER-present and is NOT
covered here — that is Phase-2 DoD Proof #2, which needs the embedded-sequence
plugin to exist.

Includes a NEGATIVE case (a synthetic log that SHOULD fail) proving the scraper
actually detects a bad loop/seek, not just green-on-everything.

Run:
    python3 tools/testing/daw-smoke/test_reaper_smoke.py
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
MODULE_PATH = HERE / "reaper_smoke.py"
SEQ_LUA = HERE / "sequence_loop_seek.lua"


def _load_module():
    spec = importlib.util.spec_from_file_location("reaper_smoke", MODULE_PATH)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


rs = _load_module()


class ExactReaperSelection(unittest.TestCase):
    def test_exact_regular_executable_is_selected_without_fallback(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = pathlib.Path(temporary) / "REAPER"
            binary.write_bytes(b"fixture")
            binary.chmod(0o755)
            self.assertEqual(rs.exact_reaper(str(binary)), binary.resolve())

    def test_relative_and_symlinked_reaper_paths_are_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = pathlib.Path(temporary) / "REAPER"
            binary.write_bytes(b"fixture")
            binary.chmod(0o755)
            link = pathlib.Path(temporary) / "REAPER-link"
            link.symlink_to(binary)
            self.assertIsNone(rs.exact_reaper("REAPER"))
            self.assertIsNone(rs.exact_reaper(str(link)))


def blk(host, seq, active=1, jump=0, dropout=0):
    return (f"[seq-loop] blk host_qn={host:.3f} seq_qn={seq:.3f} "
            f"active={active} jump={jump} dropout={dropout}")


HEADER = ["[seq-loop] loaded events=4 len_qn=4.000", "[seq-loop] play"]


def good_blocks():
    """seq tracks host exactly; includes one forward seek (block 4) and one loop
    wrap (block 6). 9 blocks, all dropout=0, active=1."""
    return [
        blk(2.0, 2.0),               # 1
        blk(2.5, 2.5),               # 2
        blk(3.0, 3.0),               # 3
        blk(5.0, 5.0, jump=1),       # 4 forward seek (host>prev, jump)
        blk(5.5, 5.5),               # 5
        blk(2.0, 2.0, jump=1),       # 6 loop wrap  (host<prev, jump)
        blk(2.5, 2.5),               # 7
        blk(3.0, 3.0),               # 8
        blk(3.5, 3.5),               # 9
    ]


def make_log(blocks, header=HEADER):
    return "\n".join([*header, *blocks, ""])


class AnalyzePass(unittest.TestCase):
    def test_clean_run_passes(self):
        v = rs.analyze_seq_loop_log(make_log(good_blocks()))
        self.assertEqual(v.code, rs.EXIT_PASS, v.reason)
        self.assertIn("PASS", v.reason)

    def test_noise_around_markers_is_tolerated(self):
        # Real REAPER stdout is full of unrelated lines; the scraper must ignore them.
        noisy = ["REAPER v7.x", "scanning plugins...", *HEADER,
                 *good_blocks(), "some unrelated trailer", ""]
        v = rs.analyze_seq_loop_log("\n".join(noisy))
        self.assertEqual(v.code, rs.EXIT_PASS, v.reason)


class AnalyzeFail(unittest.TestCase):
    def test_drift_after_wrap_fails(self):
        # NEGATIVE: a free-running counter that ignores the host jump. After the
        # wrap at block 6 the host returns to 2.0 but seq keeps climbing → drift.
        blocks = [
            blk(2.0, 2.0),
            blk(2.5, 2.5),
            blk(3.0, 3.0),
            blk(5.0, 5.0, jump=1),   # seek, still tracking
            blk(5.5, 5.5),
            blk(2.0, 6.0, jump=1),   # wrap: host->2.0 but seq free-ran to 6.0
            blk(2.5, 6.5),
            blk(3.0, 7.0),
            blk(3.5, 7.5),
        ]
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_FAIL, v.reason)
        self.assertIn("DRIFT", v.reason)

    def test_dropout_on_reposition_fails(self):
        # NEGATIVE: correct tracking, but the wrap block underran (dropout=1).
        blocks = good_blocks()
        blocks[5] = blk(2.0, 2.0, jump=1, dropout=1)  # the wrap block dropped out
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_FAIL, v.reason)
        self.assertIn("DROPOUT", v.reason)

    def test_tiny_drift_within_tolerance_still_passes(self):
        # Block-quantized jitter under the tolerance is not a failure.
        blocks = good_blocks()
        blocks[0] = blk(2.0, 2.02)  # 0.02 qn < default 0.05 tol
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_PASS, v.reason)

    def test_drift_just_over_tolerance_fails(self):
        blocks = good_blocks()
        blocks[0] = blk(2.0, 2.06)  # 0.06 qn > default 0.05 tol
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_FAIL, v.reason)


class AnalyzeInconclusive(unittest.TestCase):
    def test_no_loaded_marker(self):
        v = rs.analyze_seq_loop_log(make_log(good_blocks(),
                                             header=["[seq-loop] play"]))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("never loaded", v.reason)

    def test_empty_sequence(self):
        header = ["[seq-loop] loaded events=0 len_qn=0.000", "[seq-loop] play"]
        v = rs.analyze_seq_loop_log(make_log(good_blocks(), header=header))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("EMPTY", v.reason)

    def test_no_play_marker(self):
        v = rs.analyze_seq_loop_log(make_log(good_blocks(),
                                             header=["[seq-loop] loaded events=4 len_qn=4.0"]))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("transport never started", v.reason)

    def test_too_few_blocks(self):
        v = rs.analyze_seq_loop_log(make_log(good_blocks()[:3]))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("not enough", v.reason)

    def test_no_loop_or_seek_coverage(self):
        # Monotonic advance, no jump=1 anywhere → neither a wrap nor a seek was
        # exercised → cannot prove the behavior.
        blocks = [blk(2.0 + 0.5 * i, 2.0 + 0.5 * i) for i in range(9)]
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("did not exercise BOTH", v.reason)

    def test_wrap_but_no_seek_is_inconclusive(self):
        # Has a loop wrap but never a forward seek → coverage incomplete.
        blocks = [
            blk(2.0, 2.0), blk(2.5, 2.5), blk(3.0, 3.0), blk(3.5, 3.5),
            blk(2.0, 2.0, jump=1),  # wrap only
            blk(2.5, 2.5), blk(3.0, 3.0), blk(3.5, 3.5), blk(4.0, 4.0),
        ]
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("did not exercise BOTH", v.reason)

    def test_no_note_activity(self):
        # Correct tracking + full coverage + no dropout, but the sequence never
        # produced a note → we never observed it play → INCONCLUSIVE (not PASS).
        blocks = [blk(b_host, b_seq, active=0, jump=j)
                  for (b_host, b_seq, j) in (
                      (2.0, 2.0, 0), (2.5, 2.5, 0), (3.0, 3.0, 0),
                      (5.0, 5.0, 1), (5.5, 5.5, 0), (2.0, 2.0, 1),
                      (2.5, 2.5, 0), (3.0, 3.0, 0), (3.5, 3.5, 0))]
        v = rs.analyze_seq_loop_log(make_log(blocks))
        self.assertEqual(v.code, rs.EXIT_INCONCLUSIVE, v.reason)
        self.assertIn("active notes", v.reason)


class ArgParsing(unittest.TestCase):
    def test_mode_choice_present(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "sequence-loop-seek",
                              "--plugin-name", "Pulp Sequence",
                              "--plugin-path", "/nonexistent.vst3"])
        self.assertEqual(args.mode, "sequence-loop-seek")
        # Defaults wired.
        self.assertEqual(args.loop_start, 1.0)
        self.assertEqual(args.loop_end, 3.0)
        self.assertEqual(args.pos_tolerance_qn, 0.05)

    def test_loop_end_must_exceed_start(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "sequence-loop-seek",
                              "--plugin-name", "X", "--plugin-path", "/x.vst3",
                              "--loop-start", "3.0", "--loop-end", "1.0"])
        with self.assertRaises(SystemExit):
            rs.validate_mode_args(ap, args)

    def test_valid_seq_args_pass_validation(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "sequence-loop-seek",
                              "--plugin-name", "X", "--plugin-path", "/x.vst3"])
        rs.validate_mode_args(ap, args)  # must not raise

    def test_reload_mode_still_validates(self):
        # Regression: the existing modes' validation is unchanged.
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "reload",
                              "--plugin-name", "X", "--plugin-path", "/x.vst3"])
        with self.assertRaises(SystemExit):
            rs.validate_mode_args(ap, args)

    def test_help_is_a_clean_dry_run(self):
        # `--help` is the no-REAPER dry-run path; it must exit 0.
        cp = subprocess.run([sys.executable, str(MODULE_PATH), "--help"],
                            capture_output=True, text=True)
        self.assertEqual(cp.returncode, 0, cp.stderr)
        self.assertIn("sequence-loop-seek", cp.stdout)


class LuaStructure(unittest.TestCase):
    def test_lua_exists(self):
        self.assertTrue(SEQ_LUA.exists())

    def test_lua_drives_loop_and_seeks_and_handshakes(self):
        text = SEQ_LUA.read_text()
        for token in (
            "TrackFX_AddByName",       # inserts the FX
            "TrackFX_Show",            # floats the editor
            "GetSet_LoopTimeRange",    # sets the loop region
            "GetSetRepeat",            # enables repeat/loop
            "OnPlayButton",            # starts playback
            "SetEditCurPos",           # seeks the transport
            "OnStopButton",            # stops
            "reaper.defer",            # the deferred drive pump
            "FX_SHOWN",                # handshake: FX inserted
            "FX_NOT_FOUND",            # handshake: scan/insert failed
            "SEEKS_DONE",              # handshake: scripted drive complete
        ):
            self.assertIn(token, text, f"lua missing {token}")

    def test_lua_reads_loop_env(self):
        text = SEQ_LUA.read_text()
        self.assertIn("PULP_DAW_SMOKE_LOOP_START", text)
        self.assertIn("PULP_DAW_SMOKE_LOOP_END", text)


class EditorOpenMode(unittest.TestCase):
    """The fourth mode: insert, open the editor, confirm it rendered.

    Products whose editor IS the product need this and none of the hot-swap or
    transport scenarios. auval and clap-validator prove a plugin scans and
    instantiates; neither proves its window comes up.
    """

    def test_mode_is_offered(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "editor-open",
                              "--plugin-name", "Forge Modular",
                              "--plugin-path", __file__])
        self.assertEqual(args.mode, "editor-open")

    def test_needs_nothing_but_the_plugin(self):
        # The other modes each demand extra flags. Requiring any here would
        # defeat the point: the question is only whether the thing loads and
        # draws.
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "editor-open",
                              "--plugin-name", "Forge Modular",
                              "--plugin-path", __file__])
        rs.validate_mode_args(ap, args)   # must not raise or exit

    def test_a_missing_plugin_is_not_a_pass(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "editor-open",
                              "--plugin-name", "Nope",
                              "--plugin-path", "/tmp/definitely-not-here.vst3"])
        rc = rs.run_editor_open_mode(pathlib.Path("/nonexistent/REAPER"), args)
        self.assertNotEqual(rc, rs.EXIT_PASS)

    def test_every_exit_runs_full_cleanup(self):
        args = argparse.Namespace(plugin_path=__file__, plugin_name="X",
                                  format="clap", timeout=1)
        session = mock.MagicMock()
        session.place_plugin.return_value = rs.EXIT_FAIL
        with mock.patch.object(rs, "ReaperSession", return_value=session):
            self.assertEqual(rs.run_editor_open_mode(pathlib.Path("/reaper"), args),
                             rs.EXIT_FAIL)
        session.cleanup.assert_called_once_with()

    def test_pass_requires_two_stable_nonblank_editor_frames(self):
        args = argparse.Namespace(plugin_path=__file__, plugin_name="X",
                                  format="clap", timeout=1)
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        session.captured_log.return_value = ""
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs.time, "sleep"), \
             mock.patch.object(rs, "_floating_editor_bounds", return_value=(1, 2, 640, 480)), \
             mock.patch.object(rs, "_editor_rect_in", side_effect=[(10, 20, 600, 420),
                                                                   (11, 20, 600, 420)]) as pixels:
            self.assertEqual(rs.run_editor_open_mode(pathlib.Path("/reaper"), args),
                             rs.EXIT_PASS)
        self.assertEqual(pixels.call_count, 2)
        self.assertTrue(all(call.args[1] is session.portable
                            for call in pixels.call_args_list))
        session.cleanup.assert_called_once_with()

    def test_a_shown_but_unpainted_editor_is_not_a_pass(self):
        args = argparse.Namespace(plugin_path=__file__, plugin_name="X",
                                  format="clap", timeout=1)
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs.time, "sleep"), \
             mock.patch.object(rs, "_floating_editor_bounds", return_value=(1, 2, 640, 480)), \
             mock.patch.object(rs, "_editor_rect_in", return_value=None):
            self.assertEqual(rs.run_editor_open_mode(pathlib.Path("/reaper"), args),
                             rs.EXIT_INCONCLUSIVE)


class PerRunBuildLog(unittest.TestCase):
    def test_selects_only_a_log_created_after_the_build_request(self):
        with tempfile.TemporaryDirectory() as td:
            runs = pathlib.Path(td)
            old = runs / "old.log"
            old.write_text("old")
            existing = {old}
            self.assertIsNone(rs._new_run_log(runs, existing))
            new = runs / "20260806-120000.log"
            new.write_text("new")
            self.assertEqual(rs._new_run_log(runs, existing), new)


class AuAlreadyInstalled(unittest.TestCase):
    """An AU that is already installed is the case worth proving, not a clash.

    The AU leg copies the component into ~/Library/Audio/Plug-Ins/Components
    and removes it again afterwards, and it refused outright when something
    was already there -- a guard against deleting somebody's real plugin on
    teardown. But the component being there IS the normal state: it is how the
    host finds it, and it is what a signed, notarized, installed AU looks like.
    So the AU leg could not run on any machine anyone would actually test on,
    and reported FAIL for a reason that had nothing to do with the plugin.

    Now the same path is used in place and NOT uninstalled; a different path
    still refuses.
    """

    def setUp(self):
        env = mock.patch.dict(os.environ)
        env.start()
        self.addCleanup(env.stop)
        for key in ("SSH_CONNECTION", "SSH_TTY"):
            os.environ.pop(key, None)

    def _prep(self, plugin_path):
        import argparse
        args = argparse.Namespace(format="au", plugin_path=str(plugin_path),
                                  mode="editor-open", plugin_name="X")
        smoke = rs.ReaperSession.__new__(rs.ReaperSession)
        smoke.args = args
        smoke.au_installed = None
        return smoke

    def test_the_installed_component_is_used_in_place(self):
        with tempfile.TemporaryDirectory() as home:
            comps = pathlib.Path(home) / "Library/Audio/Plug-Ins/Components"
            comps.mkdir(parents=True)
            comp = comps / "Forge Modular.component"
            comp.mkdir()
            smoke = self._prep(comp)
            with mock.patch.dict(os.environ, {"HOME": home}):
                smoke.portable = pathlib.Path(home) / "portable"
                smoke.scan_dir = pathlib.Path(home) / "scan"
                smoke.portable.mkdir(); smoke.scan_dir.mkdir()
                smoke.args.plugin_path = str(comp)
                rc = rs.ReaperSession.place_plugin(smoke)
            self.assertIsNone(rc, "an already-installed AU must not be refused")
            self.assertIsNone(smoke.au_installed,
                              "teardown must not uninstall what it did not install")
            self.assertTrue(comp.exists())

    def test_a_different_component_still_refuses(self):
        with tempfile.TemporaryDirectory() as home:
            comps = pathlib.Path(home) / "Library/Audio/Plug-Ins/Components"
            comps.mkdir(parents=True)
            (comps / "Forge Modular.component").mkdir()
            other = pathlib.Path(home) / "build" / "Forge Modular.component"
            other.mkdir(parents=True)
            smoke = self._prep(other)
            with mock.patch.dict(os.environ, {"HOME": home}):
                smoke.portable = pathlib.Path(home) / "portable"
                smoke.scan_dir = pathlib.Path(home) / "scan"
                smoke.portable.mkdir(); smoke.scan_dir.mkdir()
                smoke.args.plugin_path = str(other)
                rc = rs.ReaperSession.place_plugin(smoke)
            self.assertEqual(rc, rs.EXIT_FAIL,
                             "a DIFFERENT build must still not clobber an install")

    def test_ssh_skips_before_installing(self):
        with tempfile.TemporaryDirectory() as home:
            root = pathlib.Path(home)
            plugin = root / "build/Forge Modular.component"
            plugin.mkdir(parents=True)
            smoke = self._prep(plugin)
            smoke.portable = root / "portable"
            smoke.scan_dir = root / "scan"
            smoke.portable.mkdir()
            smoke.scan_dir.mkdir()
            for key in ("SSH_CONNECTION", "SSH_TTY"):
                with self.subTest(key=key), mock.patch.dict(os.environ, {"HOME": home, key: "fixture"}):
                    self.assertEqual(smoke.place_plugin(), rs.EXIT_SKIP)
                    self.assertIsNone(smoke.au_installed)
                    self.assertFalse((root / "Library/Audio/Plug-Ins/Components").exists())


class EditorBuildMode(unittest.TestCase):
    """Pressing Build INSIDE the host, which editor-open does not do.

    editor-open proves the window comes up. It cannot prove the product works
    there: the generator is spawned BY the plugin, and a plugin whose editor
    draws perfectly can still never reach it -- the standalone did exactly
    that once, because an app launched from Finder inherits no PATH. Only a
    press inside the host tests that path.
    """

    def test_mode_is_offered_and_needs_nothing_extra(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "editor-build",
                              "--plugin-name", "Forge Modular",
                              "--plugin-path", __file__])
        self.assertEqual(args.mode, "editor-build")
        rs.validate_mode_args(ap, args)   # must not raise or exit

    def test_every_exit_runs_full_cleanup(self):
        args = argparse.Namespace(plugin_path=__file__, plugin_name="X",
                                  format="clap", timeout=1)
        session = mock.MagicMock()
        session.place_plugin.return_value = rs.EXIT_FAIL
        with mock.patch.object(rs, "ReaperSession", return_value=session):
            self.assertEqual(rs.run_editor_build_mode(pathlib.Path("/reaper"), args),
                             rs.EXIT_FAIL)
        session.cleanup.assert_called_once_with()

    def test_it_does_not_drive_the_screen_at_all(self):
        """No clicks, no keystrokes, no screen coordinates.

        The earlier version of this mode pressed the editor's Build button by
        posting synthetic events at computed coordinates. It typed a prompt
        into somebody's terminal twice -- once believing "REAPER is frontmost"
        while its window sat buried, once taking that terminal's dark
        background for the plugin's editor. Each guard was correct and each
        was defeated by the next assumption.

        The claim being proven is that the generator runs when the PLUGIN
        spawns it, inheriting the host's environment. That is just as true
        asked through a file as asked through a button, and a file cannot
        land on somebody else's window.
        """
        src = open(rs.__file__ if hasattr(rs, "__file__")
                   else MODULE_PATH).read()
        body = src[src.index("def run_editor_build_mode"):]
        body = body[:body.index("\ndef ", 1)]
        for banned in ("uidriver", "screencapture", "click(", "\"type\"",
                       "AXRaise"):
            self.assertNotIn(banned, body,
                             f"editor-build still reaches for {banned!r} — "
                             f"it must not drive the screen")


class KeyboardRoutingMode(unittest.TestCase):
    """The mode that proves which keys the DAW still receives.

    Its whole value is the negative half — a plugin that silently swallows
    Space looks correct from every vantage point inside the plugin — so these
    cases pin that a missing signal reads as INCONCLUSIVE or FAIL and never as
    a PASS, and that no synthetic key is posted until the editor is proven to
    be the window it would land in.
    """

    def _args(self):
        return argparse.Namespace(plugin_path=__file__, plugin_name="X",
                                  format="clap", timeout=1)

    def test_it_refuses_to_type_at_an_unproven_window(self):
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        session.portable = pathlib.Path(tempfile.mkdtemp())
        (session.portable / "transport.txt").write_text("play=0 undo=")
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs, "_floating_editor_bounds",
                               return_value=(0, 0, 400, 300)), \
             mock.patch.object(rs, "_reaper_editor_is_front", return_value=False), \
             mock.patch.object(rs, "_press") as press, \
             mock.patch.object(rs.time, "sleep"):
            code = rs.run_keyboard_routing_mode(pathlib.Path("/reaper"), self._args())
        self.assertEqual(code, rs.EXIT_INCONCLUSIVE)
        press.assert_not_called()

    def test_no_transport_journal_is_never_a_pass(self):
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        session.portable = pathlib.Path(tempfile.mkdtemp())
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs, "_press") as press, \
             mock.patch.object(rs.time, "sleep"):
            code = rs.run_keyboard_routing_mode(pathlib.Path("/reaper"), self._args())
        self.assertEqual(code, rs.EXIT_INCONCLUSIVE)
        press.assert_not_called()

    def test_a_swallowed_space_fails(self):
        """The bug this mode exists for: the transport never moves."""
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        session.portable = pathlib.Path(tempfile.mkdtemp())
        journal = session.portable / "transport.txt"
        journal.write_text("play=0 undo=")
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs, "_floating_editor_bounds",
                               return_value=(0, 0, 400, 300)), \
             mock.patch.object(rs, "_reaper_editor_is_front", return_value=True), \
             mock.patch.object(rs, "_press", return_value=True), \
             mock.patch.object(rs.time, "sleep"):
            code = rs.run_keyboard_routing_mode(pathlib.Path("/reaper"), self._args())
        self.assertEqual(code, rs.EXIT_FAIL)

    def test_a_refused_synthetic_key_is_a_skip_not_a_pass(self):
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.run_until_fx_shown.return_value = None
        session.portable = pathlib.Path(tempfile.mkdtemp())
        (session.portable / "transport.txt").write_text("play=0 undo=")
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
             mock.patch.object(rs, "_floating_editor_bounds",
                               return_value=(0, 0, 400, 300)), \
             mock.patch.object(rs, "_reaper_editor_is_front", return_value=True), \
             mock.patch.object(rs, "_press", return_value=False), \
             mock.patch.object(rs.time, "sleep"):
            code = rs.run_keyboard_routing_mode(pathlib.Path("/reaper"), self._args())
        self.assertEqual(code, rs.EXIT_SKIP)

    def test_the_lua_journals_the_hosts_own_state(self):
        text = (rs.KEY_ROUTING_LUA).read_text()
        for needed in ("GetPlayState", "Undo_CanUndo2", "PULP_DAW_SMOKE_JOURNAL",
                       "TrackFX_Show"):
            self.assertIn(needed, text,
                          f"the keyboard-routing lua must read {needed}")



class GpuFaultMode(unittest.TestCase):
    """WP-h1: one GPU fault mid-render, audio nulled against a CPU reference.

    The live path is driven here with a mocked REAPER session whose "plug-in"
    writes the same artifacts a real one would (the dry-run synthesizer), so
    the harness's own sequencing — scan-instance cleanup, arming handshake,
    render wait, crash detection, receipt — is exercised without REAPER.
    """

    FRAMES, FAULT, POST = 9600, 3000, 4800

    def args(self, tmp: pathlib.Path, **kw):
        ap = rs.build_parser()
        bundle = tmp / "Fault.clap"
        (bundle / "Contents" / "MacOS").mkdir(parents=True, exist_ok=True)
        (bundle / "Contents" / "MacOS" / "Fault").write_bytes(b"binary")
        argv = ["--mode", "gpu-fault", "--gpu-fault", kw.pop("fault", "force_loss_between"),
                "--plugin-name", "Pulp GPU Fault Continuity", "--plugin-path", str(bundle),
                "--format", "clap", "--timeout", "5",
                "--stimulus-frames", str(self.FRAMES), "--fault-at-sample", str(self.FAULT),
                "--window-pre", "1000", "--window-post", str(self.POST),
                "--out-dir", str(tmp / "run")]
        args = ap.parse_args(argv)
        # The mocked "live" runs here are synthetic, so they use the dry-run
        # window floor to keep the pure-Python reference fast.
        with mock.patch.object(rs, "LIVE_WINDOW_POST_FLOOR", rs.DRY_RUN_WINDOW_POST_FLOOR):
            rs.validate_mode_args(ap, args)
        return args

    def fake_session(self, tmp: pathlib.Path, args, *, crash=False, refuse=False,
                     break_fallback=False):
        lib = rs._gpu_fault_lib()
        session = mock.MagicMock()
        session.place_plugin.return_value = None
        session.portable = tmp / "portable"
        session.portable.mkdir(exist_ok=True)
        session.reaper_out = tmp / "reaper.out.txt"
        session.reaper_out.write_text("REAPER stdout\n", encoding="utf-8")
        run_dir = pathlib.Path(args.out_dir)
        status = session.portable / "status.txt"

        def shown(env, status_path, script, before_scripted):
            # A stale claim from the scan launch must be gone before the real one.
            (run_dir / "claim").write_text("scan", encoding="utf-8")
            before_scripted()
            assert not (run_dir / "claim").exists()
            assert env["PULP_GPU_FAULT_STIMULUS"].endswith("stimulus.wav")
            assert env["PULP_GPU_FAULT_REQUEST"].endswith("fault-request.json")
            lib.synthesize_run(run_dir, fault=args.gpu_fault, fault_sample=args.fault_at_sample,
                               frames=args.stimulus_frames, break_fallback=break_fallback,
                               nonce=env["PULP_GPU_FAULT_NONCE"], pid=4242,
                               tail=args.window_post)
            if refuse:
                (run_dir / "events.jsonl").write_text(
                    '{"event":"prepared","path":"shared_memory"}\n'
                    '{"event":"fault_refused","reason":"no seam"}\n', encoding="utf-8")
            status_path.write_text("RENDER_DONE file=x", encoding="utf-8")
            return None

        session.run_until_fx_shown.side_effect = shown
        session.proc.pid = 4242
        session.proc.poll.return_value = 139 if crash else None
        session.proc.returncode = 139 if crash else None
        return session

    def run_mode(self, tmp, quiet=True, **kw):
        flags = {k: kw.pop(k) for k in ("crash", "refuse", "break_fallback") if k in kw}
        args = self.args(tmp, **kw)
        session = self.fake_session(tmp, args, **flags)
        preflight = ({"status": "passed", "quiet_host": True, "reasons": []} if quiet else
                     {"status": "blocked", "quiet_host": False, "reasons": ["load"]})
        with mock.patch.object(rs, "ReaperSession", return_value=session), \
                mock.patch.object(rs, "_host_preflight", return_value=preflight), \
                mock.patch.object(rs, "_reaper_version", return_value="7.79"):
            rc = rs.run_gpu_fault_mode(pathlib.Path("/reaper"), args)
        session.cleanup.assert_called_once_with()
        receipt = pathlib.Path(args.out_dir) / "receipt.json"
        return rc, (json.loads(receipt.read_text(encoding="utf-8")) if receipt.exists() else None)

    def test_mode_and_fault_kinds_are_offered(self):
        ap = rs.build_parser()
        for kind in ("force_loss_before", "force_loss_between", "force_loss_after",
                     "delay_completion", "worker_stall", "missing_completion",
                     "render_force_loss", "positive_control"):
            args = ap.parse_args(["--mode", "gpu-fault", "--gpu-fault", kind, "--dry-run"])
            rs.validate_mode_args(ap, args)

    def test_a_fault_kind_is_required(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "gpu-fault", "--dry-run"])
        with self.assertRaises(SystemExit), mock.patch("sys.stderr"):
            rs.validate_mode_args(ap, args)

    def test_a_live_run_needs_a_one_second_window(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "gpu-fault", "--gpu-fault", "worker_stall",
                              "--plugin-name", "X", "--plugin-path", __file__,
                              "--window-post", "4800"])
        with self.assertRaises(SystemExit), mock.patch("sys.stderr"):
            rs.validate_mode_args(ap, args)

    def test_the_fault_must_fall_inside_the_stimulus(self):
        ap = rs.build_parser()
        args = ap.parse_args(["--mode", "gpu-fault", "--gpu-fault", "worker_stall", "--dry-run",
                              "--stimulus-frames", "100", "--fault-at-sample", "100"])
        with self.assertRaises(SystemExit), mock.patch("sys.stderr"):
            rs.validate_mode_args(ap, args)

    def test_continuous_audio_through_the_fault_passes(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc, receipt = self.run_mode(pathlib.Path(tmp))
        self.assertEqual(rc, rs.EXIT_PASS)
        self.assertEqual(receipt["verdict"], "pass")
        self.assertEqual(receipt["trigger_transport"], "in_process_file")
        self.assertTrue(receipt["host_quiet"])

    def test_a_busy_host_is_never_upgraded_to_pass(self):
        # The quiet-host rule: the same clean run on a host whose preflight
        # was not quiet is INCONCLUSIVE (host_not_quiet).
        with tempfile.TemporaryDirectory() as tmp:
            rc, receipt = self.run_mode(pathlib.Path(tmp), quiet=False)
        self.assertEqual(rc, rs.EXIT_INCONCLUSIVE)
        self.assertFalse(receipt["host_quiet"])
        self.assertTrue(any(r.startswith("host_not_quiet") for r in receipt["verdict_reasons"]))
        self.assertEqual(receipt["host"]["reaper_version"], "7.79")

    def test_silence_after_the_fault_fails_at_the_fault_sample(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc, receipt = self.run_mode(pathlib.Path(tmp), break_fallback=True)
        self.assertEqual(rc, rs.EXIT_FAIL)
        self.assertEqual(receipt["nulls"]["plugin"]["first_deviating_sample"], self.FAULT)

    def test_a_host_crash_on_render_loss_is_recorded_as_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc, receipt = self.run_mode(pathlib.Path(tmp), fault="render_force_loss",
                                        crash=True)
        self.assertEqual(rc, rs.EXIT_FAIL)
        self.assertFalse(receipt["host_alive"])
        self.assertEqual(receipt["verdict_reasons"], ["host process died during the run"])

    def test_a_refused_fault_is_inconclusive_and_writes_no_receipt(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc, receipt = self.run_mode(pathlib.Path(tmp), refuse=True)
        self.assertEqual(rc, rs.EXIT_INCONCLUSIVE)
        self.assertIsNone(receipt)

    def test_every_exit_runs_full_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = self.args(pathlib.Path(tmp))
            session = mock.MagicMock()
            session.place_plugin.return_value = rs.EXIT_FAIL
            with mock.patch.object(rs, "ReaperSession", return_value=session), \
                    mock.patch.object(rs, "_host_preflight",
                                      return_value={"status": "x", "quiet_host": False,
                                                    "reasons": []}):
                self.assertEqual(rs.run_gpu_fault_mode(pathlib.Path("/reaper"), args),
                                 rs.EXIT_FAIL)
            session.cleanup.assert_called_once_with()

    def test_the_lua_handshakes_and_renders_only_after_go(self):
        lua = rs.GPU_FAULT_LUA.read_text(encoding="utf-8")
        for needle in ("FX_SHOWN", "RENDERING_REALTIME", "RENDERING_OFFLINE", "RENDER_DONE",
                       "GO_TIMEOUT", "PULP_GPU_FAULT_GO", "Main_OnCommand(41824",
                       "TrackFX_Show", "RENDER_1X 0", "Main_SaveProjectEx"):
            self.assertIn(needle, lua)
        # Armed first, then the online (realtime) render where the fault fires,
        # then the offline bounce of the reopened project.
        go = lua.index("file_exists(go_path)")
        self.assertLess(go, lua.index('write_status("RENDERING_REALTIME")'))
        self.assertLess(lua.index('write_status("RENDERING_REALTIME")'),
                        lua.index("reaper.defer(offline_bounce)"))

    def test_preconditions_make_a_clean_null_inconclusive(self):
        lib = rs._gpu_fault_lib()
        cases = {
            "staged": ('"path": "shared_memory"', '"path": "staged"'),
            "overflow": (None, '{"event": "capture_overflow", "dropped_records": 1}'),
            "render loss not performed": (None, None),
        }
        for name, (old, new) in cases.items():
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                run = pathlib.Path(tmp)
                fault = "render_force_loss" if name.startswith("render") else "worker_stall"
                lib.synthesize_run(run, fault=fault, fault_sample=self.FAULT,
                                   frames=self.FRAMES, window_post=self.POST)
                events = (run / "events.jsonl").read_text(encoding="utf-8")
                if name.startswith("render"):
                    events = events.replace('"performed": true', '"performed": false')
                elif old:
                    events = events.replace(old, new)
                else:
                    events += new + "\n"
                (run / "events.jsonl").write_text(events, encoding="utf-8")
                result = lib.evaluate_run(run, fault=fault, fault_sample=self.FAULT,
                                          tolerance=1e-4, window_pre=100, window_post=self.POST,
                                          host_alive=True, bounce_path=run / "bounce.wav",
                                          realtime_path=run / "realtime.wav")
                self.assertEqual(result["verdict"], "inconclusive", result["verdict_reasons"])
                # Positive control: the untouched run passes.
                lib.synthesize_run(run, fault=fault, fault_sample=self.FAULT, frames=self.FRAMES,
                                   window_post=self.POST)
                result = lib.evaluate_run(run, fault=fault, fault_sample=self.FAULT,
                                          tolerance=1e-4, window_pre=100, window_post=self.POST,
                                          host_alive=True, bounce_path=run / "bounce.wav",
                                          realtime_path=run / "realtime.wav")
                self.assertEqual(result["verdict"], "pass", result["verdict_reasons"])

    def test_dry_run_needs_no_reaper(self):
        with tempfile.TemporaryDirectory() as tmp:
            rc = subprocess.run(
                [sys.executable, str(MODULE_PATH), "--mode", "gpu-fault", "--gpu-fault", "worker_stall",
                 "--dry-run", "--stimulus-frames", str(self.FRAMES), "--fault-at-sample",
                 str(self.FAULT), "--window-pre", "1000", "--window-post", str(self.POST),
                 "--out-dir", tmp,
                 "--reaper-bin", "/nonexistent/REAPER"],
                capture_output=True, text=True, encoding="utf-8", check=False).returncode
        self.assertEqual(rc, rs.EXIT_PASS)


class PreWarmCache(unittest.TestCase):
    """The pre-warm must wait for a scanned entry, not a section header."""

    HEADER_ONLY = "[Pulp GPU Fault Continuity.clap]\n_=801A5C0AEB61DD01\n\n"
    SCANNED = HEADER_ONLY.rstrip("\n") + (
        "\ncom.pulp.gpu-fault-continuity=0|Pulp GPU Fault Continuity (Pulp)\n")

    def test_a_section_header_alone_is_not_published(self):
        self.assertFalse(rs.cache_publishes(self.HEADER_ONLY, "Pulp GPU Fault Continuity"))

    def test_a_scanned_entry_is_published(self):
        self.assertTrue(rs.cache_publishes(self.SCANNED, "pulp gpu fault continuity"))

    def test_vst3_cache_entry_is_published(self):
        vst3 = "[vstcache]\nPulpGain.vst3=00A1,1234{ABCD,PulpGain (Pulp)\n"
        self.assertTrue(rs.cache_publishes(vst3, "PulpGain"))
        self.assertFalse(rs.cache_publishes("[vstcache]\n", "PulpGain"))

class FormatIsAsked(unittest.TestCase):
    """--format has to decide which plugin REAPER inserts.

    TrackFX_AddByName with a bare name lets REAPER pick whichever format it
    finds first. A crash report from a `--format clap` run named
    com.generous.forge.modular.au, so the CLAP leg had been proving the AU --
    and the three format legs were one leg wearing three hats.
    """

    def test_each_format_asks_for_that_format(self):
        import argparse
        seen = {}
        for fmt, prefix in (("vst3", "VST3:"), ("clap", "CLAP:"), ("au", "AU:")):
            args = argparse.Namespace(format=fmt, plugin_name="Forge Modular",
                                      mode="editor-open", plugin_path=__file__,
                                      timeout=30)
            env = rs._common_env(args, pathlib.Path("/tmp/status"))
            seen[fmt] = env["PULP_DAW_SMOKE_FX"]
            self.assertTrue(env["PULP_DAW_SMOKE_FX"].startswith(prefix),
                            f"{fmt} asked for {env['PULP_DAW_SMOKE_FX']!r}")
        self.assertEqual(len(set(seen.values())), 3,
                         f"the three formats must ask for three things: {seen}")



class BundleCopyTest(unittest.TestCase):
    def _bundle(self, root: pathlib.Path) -> pathlib.Path:
        bundle = root / "Thing.clap"
        (bundle / "Contents" / "MacOS").mkdir(parents=True)
        (bundle / "Contents" / "MacOS" / "Thing").write_text("binary")
        (bundle / "Contents" / "Current").symlink_to("MacOS")
        return bundle

    def test_off_macos_the_bundle_is_copied_without_ditto(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = self._bundle(pathlib.Path(tmp))
            dst = pathlib.Path(tmp) / "scan" / "Thing.clap"
            with mock.patch.object(rs.sys, "platform", "linux"), \
                    mock.patch.object(rs.subprocess, "run") as run:
                rs.copy_bundle_preserving_signature(bundle, dst)
            run.assert_not_called()
            self.assertEqual((dst / "Contents" / "MacOS" / "Thing").read_text(), "binary")
            self.assertTrue((dst / "Contents" / "Current").is_symlink())

    def test_on_macos_the_bundle_is_copied_with_ditto(self):
        with tempfile.TemporaryDirectory() as tmp:
            bundle = self._bundle(pathlib.Path(tmp))
            dst = pathlib.Path(tmp) / "Thing.clap"
            with mock.patch.object(rs.sys, "platform", "darwin"), \
                    mock.patch.object(rs.subprocess, "run") as run:
                rs.copy_bundle_preserving_signature(bundle, dst.with_name("copy.clap"))
            run.assert_called_once_with(["ditto", str(bundle), str(dst.with_name("copy.clap"))], check=True)


class DoesNotWreckSomebodysReaper(unittest.TestCase):
    """This harness ships in Pulp. It must be safe on a machine someone uses.

    Two faults did real damage before these existed. It launched REAPER with an
    EMPTY portable config, so every run came up as a fresh install -- licence
    prompt, first-run preferences, audio-hardware setup, again and again. And
    it ran `pkill -x REAPER`, killing the session the person at the keyboard
    was working in, which read to them as REAPER restarting by itself.
    """

    def _session(self, home):
        import argparse
        s = rs.ReaperSession.__new__(rs.ReaperSession)
        s.args = argparse.Namespace(format="clap", plugin_path=str(home),
                                    plugin_name="X", mode="editor-open")
        s.portable = pathlib.Path(home) / "portable"
        s.scan_dir = pathlib.Path(home) / "scan"
        s.portable.mkdir(parents=True)
        s.scan_dir.mkdir(parents=True)
        s.au_installed = None
        return s

    def test_the_users_settings_are_carried_not_discarded(self):
        with tempfile.TemporaryDirectory() as home:
            real = pathlib.Path(home) / "Library/Application Support/REAPER"
            real.mkdir(parents=True)
            (real / "reaper.ini").write_text(
                "[REAPER]\naudioconfig=coreaudio\naudio_device=Built-in\n"
                "vstpath=/somewhere/of/theirs\n[moreprefs]\nfoo=bar\n")
            (real / "reaper-license.rk").write_text("LICENCE")
            plugin = pathlib.Path(home) / "Thing.clap"
            plugin.mkdir()
            s = self._session(home)
            s.args.plugin_path = str(plugin)
            with mock.patch.dict(os.environ, {"HOME": home}):
                rs.ReaperSession.place_plugin(s)
            ini = (s.portable / "reaper.ini").read_text()

            # Their audio device and their other preferences survive, so
            # REAPER does not ask for them again.
            self.assertIn("audioconfig=coreaudio", ini)
            self.assertIn("audio_device=Built-in", ini)
            self.assertIn("foo=bar", ini)
            # Their licence travels, so it does not prompt for one.
            self.assertTrue((s.portable / "reaper-license.rk").exists())
            # Only the scan paths are ours.
            self.assertIn(str(s.scan_dir), ini)
            self.assertNotIn("/somewhere/of/theirs", ini)
            # And their real config is never written to.
            self.assertEqual((real / "reaper.ini").read_text().count("[REAPER]"), 1)
            self.assertNotIn(str(s.scan_dir), (real / "reaper.ini").read_text())

    def test_it_still_works_with_no_reaper_config_at_all(self):
        with tempfile.TemporaryDirectory() as home:
            plugin = pathlib.Path(home) / "Thing.clap"
            plugin.mkdir()
            s = self._session(home)
            s.args.plugin_path = str(plugin)
            with mock.patch.dict(os.environ, {"HOME": home}):
                rs.ReaperSession.place_plugin(s)
            ini = (s.portable / "reaper.ini").read_text()
            self.assertIn("[REAPER]", ini)
            self.assertIn(str(s.scan_dir), ini)

    def test_it_does_not_kill_a_reaper_it_did_not_start(self):
        with mock.patch.object(rs.subprocess, "run") as run:
            rs.kill_reaper()
        for call in run.call_args_list:
            self.assertNotIn("pkill", call.args[0],
                             "killed every REAPER, including somebody's session")

    def test_it_stops_and_reaps_the_exact_child_it_started(self):
        proc = mock.Mock()
        proc.poll.return_value = None
        proc.wait.side_effect = [rs.subprocess.TimeoutExpired("REAPER", 2), 0]

        rs.stop_reaper_process(proc)

        proc.terminate.assert_called_once_with()
        proc.kill.assert_called_once_with()
        self.assertEqual(proc.wait.call_count, 2)

    def test_it_never_signals_an_already_reaped_child(self):
        proc = mock.Mock()
        proc.poll.return_value = 0

        rs.stop_reaper_process(proc)

        proc.terminate.assert_not_called()
        proc.kill.assert_not_called()

    def test_prewarm_settles_after_cache_publish_before_scripted_launch(self):
        """A visible cache entry still needs a scanner settle window.

        REAPER has been observed to write the CLAP descriptor and then finish
        its scan asynchronously.  Launching the scripted instance immediately
        after the write races that finalization and returns FX_NOT_FOUND.
        """
        with tempfile.TemporaryDirectory() as temporary:
            portable = pathlib.Path(temporary)
            cache = portable / "reaper-clapplugins.ini"
            cache.write_text("[Native Nodal Proof.clap]\n"
                             "com.pulp.native-nodal-proof=0|Native Nodal Proof (Pulp)\n",
                             encoding="utf-8")
            status = portable / "status.txt"
            status.write_text("FX_SHOWN", encoding="utf-8")

            session = rs.ReaperSession.__new__(rs.ReaperSession)
            session.reaper = pathlib.Path("/fake/REAPER")
            session.portable = portable
            session.reaper_out = portable / "reaper.out.txt"
            session.args = argparse.Namespace(
                plugin_name="Native Nodal Proof", timeout=3,
                plugin_path="/build/Native Nodal Proof.clap")
            session.proc = None

            warm = mock.Mock()
            warm.pid = 1
            scripted = mock.Mock()
            scripted.pid = 2
            with mock.patch.object(rs.subprocess, "Popen",
                                   side_effect=[warm, scripted]), \
                 mock.patch.object(rs, "stop_reaper_process") as stop, \
                 mock.patch.object(rs.time, "sleep") as sleep:
                self.assertIsNone(session.run_until_fx_shown({}, status))

            stop.assert_called_once_with(warm)
            sleep.assert_any_call(rs.PREWARM_CACHE_SETTLE_SECONDS)


guard = rs.guard


class IsolatedConfig(unittest.TestCase):
    """Only the plug-in under test may be scanned.

    Another team's stale synths in ~/Library/Audio/Plug-Ins/VST3 crashed
    REAPER's scan subprocess, which armed AppKit's crash-restore alert for
    every later launch.  A scan root left at the user's value lets that in.
    """

    BASE = ("[REAPER]\naudio_device=Built-in\n"
            "vstpath64=/Users/x/Library/Audio/Plug-Ins/VST3\n"
            "vstpath_arm64=/Library/Audio/Plug-Ins/VST3;~/Library/Audio/Plug-Ins/VST3\n"
            "clap_path_macos-x86_64=/Library/Audio/Plug-Ins/CLAP\n"
            "CLAP_PATH=/Library/Audio/Plug-Ins/CLAP\n"
            "lv2path_mac=/Library/Audio/Plug-Ins/LV2\n"
            "lastproject=/Users/x/Private.RPP\n"
            "[Recent]\nrecent01=/Users/x/Other.RPP\n")

    def test_every_scan_root_points_at_the_scan_dir(self):
        text = guard.isolated_ini_text(self.BASE, "/tmp/scan", "arm64")
        self.assertNotIn("Plug-Ins", text)
        roots = [line for line in text.splitlines() if guard.SCAN_PATH_KEY.match(line)]
        self.assertTrue(roots)
        for line in roots:
            self.assertEqual(line.split("=", 1)[1], "/tmp/scan", line)
        for key in ("vstpath", "vstpath64", "vstpath_arm64", "clap_path_macos-aarch64"):
            self.assertIn(f"{key}=/tmp/scan", text)

    def test_user_preferences_survive_but_their_sessions_do_not(self):
        text = guard.isolated_ini_text(self.BASE, "/tmp/scan", "arm64")
        self.assertIn("audio_device=Built-in", text)
        self.assertNotIn("Private.RPP", text)
        self.assertNotIn("Other.RPP", text)
        self.assertIn("loadlastproj=0", text)

    def test_the_session_writes_the_isolated_config(self):
        with tempfile.TemporaryDirectory() as home:
            real = pathlib.Path(home) / "Library/Application Support/REAPER"
            real.mkdir(parents=True)
            (real / "reaper.ini").write_text(self.BASE, encoding="utf-8")
            plugin = pathlib.Path(home) / "Thing.clap"
            plugin.mkdir()
            s = rs.ReaperSession.__new__(rs.ReaperSession)
            s.args = argparse.Namespace(format="clap", plugin_path=str(plugin),
                                        plugin_name="Thing", mode="editor-open")
            s.portable = pathlib.Path(home) / "portable"
            s.scan_dir = pathlib.Path(home) / "scan"
            s.portable.mkdir()
            s.scan_dir.mkdir()
            s.au_installed = None
            with mock.patch.dict(os.environ, {"HOME": home}):
                rs.ReaperSession.place_plugin(s)
            ini = (s.portable / "reaper.ini").read_text(encoding="utf-8")
            self.assertNotIn("Plug-Ins", ini)


class ForeignCacheEntries(unittest.TestCase):
    def test_a_foreign_vst3_and_clap_bundle_are_named(self):
        vst = ("[vstcache]\nreaeq.vst.dylib=00,1,ReaEQ (Cockos)\n"
               "Thing.clap=00\nNative_Vavra_Metal.vst3=80C2\n")
        clap = "[Thing.clap]\n_=00\nid=0|Thing\n\n[Osirus.clap]\n_=00\nx=1|Osirus\n"
        self.assertEqual(guard.foreign_cache_entries(vst, "Thing.clap"),
                         ["Native_Vavra_Metal.vst3"])
        self.assertEqual(guard.foreign_cache_entries(clap, "Thing.clap"), ["Osirus.clap"])

    def test_builtins_and_the_target_are_not_foreign(self):
        vst = "[vstcache]\nreaeq.vst.dylib=00,1,ReaEQ\nMy_Synth.vst3=00\n"
        self.assertEqual(guard.foreign_cache_entries(vst, "My Synth.vst3"), [])

    def test_a_breach_stops_the_run_before_the_scripted_launch(self):
        with tempfile.TemporaryDirectory() as temporary:
            portable = pathlib.Path(temporary)
            (portable / "reaper-vstplugins_arm64.ini").write_text(
                "[vstcache]\nThing.vst3=00,1,Thing (Pulp)\nOther.vst3=00\n", encoding="utf-8")
            (portable / "reaper-install-rev.txt").write_text("1", encoding="utf-8")
            session = rs.ReaperSession.__new__(rs.ReaperSession)
            session.reaper = pathlib.Path("/fake/REAPER")
            session.portable = portable
            session.reaper_out = portable / "reaper.out.txt"
            session.args = argparse.Namespace(plugin_name="Thing", timeout=3,
                                              format="vst3", plugin_path="/b/Thing.vst3")
            session.proc = None
            warm = mock.Mock(pid=1)
            with mock.patch.object(rs.subprocess, "Popen", side_effect=[warm]) as popen, \
                 mock.patch.object(rs, "stop_reaper_process"), \
                 mock.patch.object(rs.time, "sleep"):
                self.assertEqual(session.run_until_fx_shown({}, portable / "status"),
                                 rs.EXIT_INCONCLUSIVE)
            self.assertEqual(popen.call_count, 1, "launched the scripted run anyway")


class LaunchArguments(unittest.TestCase):
    def test_cfgfile_is_read_before_the_persistence_pair(self):
        argv = guard.launch_argv("/R", "/p/reaper.ini", "/s.lua")
        self.assertEqual(argv[0], "/R")
        self.assertIn("-newinst", argv)
        self.assertLess(argv.index("-cfgfile"), argv.index("-ApplePersistenceIgnoreState"))
        self.assertEqual(argv[argv.index("-cfgfile") + 1], "/p/reaper.ini")
        self.assertEqual(argv[-2:], ["-ApplePersistenceIgnoreState", "YES"])
        self.assertLess(argv.index("/s.lua"), argv.index("-ApplePersistenceIgnoreState"))

    def test_a_profile_that_was_never_adopted_is_reported(self):
        with tempfile.TemporaryDirectory() as temporary:
            portable = pathlib.Path(temporary)
            self.assertFalse(guard.profile_in_use(portable))
            session = rs.ReaperSession.__new__(rs.ReaperSession)
            session.portable = portable
            session.args = argparse.Namespace()
            proc = mock.Mock(pid=7)
            proc.poll.return_value = None
            session.launch_times = {7: 0.0}
            with mock.patch.object(guard, "list_processes", return_value=[]), \
                 mock.patch.object(guard, "list_windows", return_value=[]):
                self.assertIn("NOT-ISOLATED", session.stall_reason(proc))
            (portable / "reaper-install-rev.txt").write_text("1", encoding="utf-8")
            with mock.patch.object(guard, "list_processes", return_value=[]), \
                 mock.patch.object(guard, "list_windows", return_value=[]):
                self.assertNotIn("NOT-ISOLATED", session.stall_reason(proc) or "")


class BusyHost(unittest.TestCase):
    def test_another_reaper_or_the_busy_flag_blocks_a_launch(self):
        self.assertIn("58954", guard.busy_reason([58954], None))
        with tempfile.TemporaryDirectory() as temporary:
            flag = pathlib.Path(temporary) / "ONSCREEN-BUSY"
            self.assertIsNone(guard.busy_reason([], flag))
            flag.write_text("busy", encoding="utf-8")
            self.assertIn("busy flag", guard.busy_reason([], flag))

    def test_it_waits_for_the_host_then_proceeds(self):
        answers = iter([[1], [1], []])
        now = [0.0]
        reason = rs.wait_for_free_host(60, pids=lambda: next(answers), flag=lambda: None,
                                       sleep=lambda s: now.__setitem__(0, now[0] + s),
                                       clock=lambda: now[0])
        self.assertIsNone(reason)

    def test_it_gives_up_at_the_deadline(self):
        now = [0.0]
        reason = rs.wait_for_free_host(10, pids=lambda: [5], flag=lambda: None,
                                       sleep=lambda s: now.__setitem__(0, now[0] + s),
                                       clock=lambda: now[0])
        self.assertIn("another REAPER", reason)

    def test_main_skips_without_launching_when_reaper_is_running(self):
        with tempfile.TemporaryDirectory() as temporary:
            binary = pathlib.Path(temporary) / "REAPER"
            binary.write_bytes(b"fixture")
            binary.chmod(0o755)
            argv = ["reaper_smoke.py", "--mode", "editor-open", "--plugin-name", "X",
                    "--plugin-path", "/x.clap", "--reaper-bin", str(binary)]
            with mock.patch.object(sys, "argv", argv), \
                 mock.patch.object(rs.guard, "running_reaper_pids", return_value=[4242]), \
                 mock.patch.object(rs, "run_mode") as run_mode:
                self.assertEqual(rs.main(), rs.EXIT_SKIP)
        run_mode.assert_not_called()


class ScopedPersistence(unittest.TestCase):
    def _runner(self, prior):
        calls = []

        def run(argv):
            calls.append(argv)
            if argv[0] == "read":
                return subprocess.CompletedProcess(argv, 0 if prior is not None else 1,
                                                   stdout=(prior or "") + "\n", stderr="")
            return subprocess.CompletedProcess(argv, 0, stdout="", stderr="")
        return run, calls

    def test_an_absent_key_is_deleted_again(self):
        run, calls = self._runner(None)
        with guard.scoped_persistence_opt_out(run):
            self.assertEqual(calls[-1][0], "write")
        self.assertEqual(calls[-1], ["delete", guard.REAPER_DEFAULTS_DOMAIN,
                                     guard.PERSISTENCE_KEY])

    def test_a_prior_value_is_restored_even_after_an_exception(self):
        run, calls = self._runner("0")
        with self.assertRaises(RuntimeError):
            with guard.scoped_persistence_opt_out(run):
                raise RuntimeError("boom")
        self.assertEqual(calls[-1], ["write", guard.REAPER_DEFAULTS_DOMAIN,
                                     guard.PERSISTENCE_KEY, "-bool", "NO"])


class StallClassification(unittest.TestCase):
    """A blocked modal or hung scan is named at once, not after the cap."""

    MAIN = guard.Proc(100, 1, 5, "/Applications/REAPER.app/Contents/MacOS/REAPER -newinst")
    SCAN = guard.Proc(101, 100, 5, "/Applications/REAPER.app/Contents/MacOS/REAPER -cfgfile "
                                   "/p/reaper.ini -__vst_scan__ /scan/Thing.vst3")

    def classify(self, procs, windows, idle=0.0):
        return guard.classify_stall(100, procs, windows, idle_seconds=idle,
                                    stall_after=30, scan_budget=60)

    def test_a_scan_subprocess_showing_a_window_is_a_blocked_modal(self):
        reason = self.classify([self.MAIN, self.SCAN],
                               [guard.Window(101, 8, 420, 180, True)])
        self.assertTrue(reason.startswith("BLOCKED-MODAL"), reason)

    def test_a_long_scan_is_hung_and_names_the_bundle(self):
        slow = guard.Proc(101, 100, 75, self.SCAN.args)
        reason = self.classify([self.MAIN, slow], [])
        self.assertTrue(reason.startswith("SCAN-HUNG"), reason)
        self.assertIn("Thing.vst3", reason)

    def test_an_idle_main_process_with_only_an_alert_is_blocked(self):
        reason = self.classify([self.MAIN], [guard.Window(100, 0, 420, 180, True)], idle=31)
        self.assertTrue(reason.startswith("BLOCKED-MODAL"), reason)

    def test_an_idle_main_window_is_not_a_modal(self):
        windows = [guard.Window(100, 0, 1146, 606, True), guard.Window(100, 0, 420, 180, True)]
        self.assertIsNone(self.classify([self.MAIN], windows, idle=31))

    def test_no_window_and_no_progress_is_stalled(self):
        self.assertTrue(self.classify([self.MAIN], [], idle=31).startswith("STALLED"))

    def test_a_progressing_launch_is_left_alone(self):
        self.assertIsNone(self.classify([self.MAIN], [guard.Window(100, 0, 420, 180, True)],
                                        idle=3))

    def test_an_unrelated_process_scan_is_not_ours(self):
        other = guard.Proc(300, 299, 500, self.SCAN.args)
        self.assertIsNone(self.classify([self.MAIN, other], []))

    def test_a_slow_scan_under_budget_with_its_progress_window_is_not_blocked(self):
        # The scan-progress window is alert-sized and drops to layer 0 once
        # REAPER loses focus; a legitimate slow scan must not read as a modal.
        slow = guard.Proc(101, 100, 45, self.SCAN.args)
        self.assertIsNone(self.classify([self.MAIN, slow],
                                        [guard.Window(100, 0, 476, 159, True)], idle=45))

    def test_ps_elapsed_times_parse(self):
        procs = guard.parse_ps("  100     1    01:05 /R -x\n  101   100 1-02:03:04 /R\n")
        self.assertEqual([p.elapsed for p in procs], [65.0, 93784.0])

    def test_a_blocked_launch_ends_the_run_without_the_cap(self):
        with tempfile.TemporaryDirectory() as temporary:
            portable = pathlib.Path(temporary)
            session = rs.ReaperSession.__new__(rs.ReaperSession)
            session.reaper = pathlib.Path("/fake/REAPER")
            session.portable = portable
            session.reaper_out = portable / "reaper.out.txt"
            session.args = argparse.Namespace(plugin_name="Thing", timeout=3,
                                              format="clap", plugin_path="/b/Thing.clap")
            session.proc = None
            warm = mock.Mock(pid=1)
            with mock.patch.object(rs.subprocess, "Popen", side_effect=[warm]), \
                 mock.patch.object(rs, "stop_reaper_process") as stop, \
                 mock.patch.object(rs.ReaperSession, "stall_reason",
                                   return_value="BLOCKED-MODAL: test"), \
                 mock.patch.object(rs.time, "sleep") as sleep:
                self.assertEqual(session.run_until_fx_shown({}, portable / "status"),
                                 rs.EXIT_INCONCLUSIVE)
            stop.assert_called_with(warm)
            self.assertLess(sleep.call_count, 5, "waited out the cap")


def test_seeded_config_never_reopens_the_users_project(tmp_path, monkeypatch):
    """The smoke must not open somebody's session, or list their filenames.

    Seeding the portable config from the real reaper.ini is deliberate — it is
    what carries the licence and the chosen audio device, so a run does not
    put a first-run wizard on screen. But it also carried `lastproject`, so an
    "isolated" REAPER opened the user's actual project; that project referenced
    a plugin the smoke had not installed, REAPER came up on a modal Project
    Load Warning, the scripted insert never ran, and the smoke reported
    INCONCLUSIVE while naming neither the dialog nor the project.
    """
    real = tmp_path / "REAPER"
    real.mkdir()
    (real / "reaper.ini").write_text(
        "[REAPER]\n"
        "lastproject=/Users/someone/Desktop/Private Session.RPP\n"
        "loadlastproj=1\n"
        "audiodevice=CoreAudio\n"
        "[Recent]\n"
        "recent01=/Users/someone/Desktop/Another Private.RPP\n"
        "recent02=/Users/someone/Music/Unreleased.RPP\n"
        "[MoreStuff]\n"
        "keepme=1\n", encoding="utf-8")
    monkeypatch.setattr(os.path, "expanduser", lambda p: p.replace(
        "~/Library/Application Support/REAPER", str(real)).replace(
        "~", str(tmp_path)))

    plugin = tmp_path / "Thing.vst3"
    plugin.mkdir()
    args = argparse.Namespace(plugin_path=str(plugin), format="vst3")
    session = rs.ReaperSession.__new__(rs.ReaperSession)
    session.args = args
    session.portable = tmp_path / "portable"
    session.portable.mkdir()
    session.scan_dir = tmp_path / "scan"
    session.scan_dir.mkdir()
    session.au_installed = None
    assert session.place_plugin() is None

    ini = (session.portable / "reaper.ini").read_text(encoding="utf-8")
    # The two that matter.
    assert "Private Session.RPP" not in ini, "it would reopen the user's project"
    assert "Unreleased.RPP" not in ini, "it copied the user's recent-project list"
    assert "loadlastproj=0" in ini
    # And the settings that are the whole reason for seeding must survive, or
    # the fix trades a modal project warning for a first-run wizard.
    assert "audiodevice=CoreAudio" in ini
    assert "keepme=1" in ini
    assert str(session.scan_dir) in ini


class WhyNoEditorWindow(unittest.TestCase):
    """An unmeasurable editor window must say which of three causes it was."""

    def _why(self, returncode, stdout, stderr):
        done = subprocess.CompletedProcess([], returncode, stdout, stderr)
        with mock.patch.object(rs.subprocess, "run", return_value=done):
            return rs._why_no_editor_window()

    def test_refused_query_is_blamed_on_the_harness(self):
        why = self._why(1, "", "execution error: not allowed assistive access (-25211)")
        self.assertIn("harness's reach", why)
        self.assertIn("-25211", why)

    def test_no_windows_names_the_display(self):
        self.assertIn("no windows", self._why(0, "", ""))

    def test_unmatched_windows_are_listed(self):
        why = self._why(0, "REAPER, Track 1", "")
        self.assertIn("Track 1", why)
        self.assertIn("none matched", why)


if __name__ == "__main__":
    unittest.main()
