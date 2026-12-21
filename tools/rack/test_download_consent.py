#!/usr/bin/env python3
"""Automatic plugin downloads wait for consent where a person is watching.

The app shows a one-time notice before the first third-party plugin is
downloaded for a patch. patch.py's half: an automatic download in a run the
app launched (FORGE_INTERACTIVE_DOWNLOADS=1) is held and reported until the
notice is answered, "ask" holds every one, and a run nobody is watching keeps
following auto_download exactly as before.
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import tempfile
import unittest
from unittest import mock

import patch

PLAN = {"fetch": [{"plugin": "Valley", "version": "2.4.5", "premium": False,
                   "owned": False, "modules": 9, "why": "'valley'"}],
        "blocked": []}


class DownloadConsentTests(unittest.TestCase):
    def run_named_fetch(self, st, env):
        installs = []

        def fake_install(plugin, version, premium, owned):
            installs.append(plugin)
            return True, f"installed {plugin}"

        out = io.StringIO()
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(patch, "settings", return_value=st), \
                mock.patch.object(patch, "named_fetch_plan", return_value=PLAN), \
                mock.patch.object(patch, "entitlements_cached", return_value=set()), \
                mock.patch.object(patch, "install_module", side_effect=fake_install), \
                mock.patch.object(patch, "inventory", return_value={}), \
                contextlib.redirect_stdout(out):
            _, fetched = patch.ensure_named_installed(
                "use valley", {}, {}, {}, {})
        consent = [json.loads(line[len(patch.DOWNLOAD_CONSENT_PREFIX):])
                   for line in out.getvalue().splitlines()
                   if line.startswith(patch.DOWNLOAD_CONSENT_PREFIX)]
        return installs, fetched, consent

    def settings_with(self, **values):
        st = dict(patch.SETTINGS_DEFAULTS)
        st.update(values)
        return st

    def test_unattended_runs_download_as_before(self):
        installs, fetched, consent = self.run_named_fetch(
            self.settings_with(), {})
        self.assertEqual(installs, ["Valley"])
        self.assertEqual(fetched, ["Valley"])
        self.assertEqual(consent, [])

    def test_the_app_holds_until_the_notice_is_answered(self):
        installs, fetched, consent = self.run_named_fetch(
            self.settings_with(), {"FORGE_INTERACTIVE_DOWNLOADS": "1"})
        self.assertEqual(installs, [])
        self.assertEqual(fetched, [])
        self.assertEqual(consent, [{"plugin": "Valley", "version": "2.4.5",
                                    "modules": 9, "why": "'valley'"}])

    def test_an_answered_notice_follows_the_choice(self):
        installs, _, consent = self.run_named_fetch(
            self.settings_with(auto_download_acknowledged=True),
            {"FORGE_INTERACTIVE_DOWNLOADS": "1"})
        self.assertEqual(installs, ["Valley"])
        self.assertEqual(consent, [])

    def test_ask_holds_every_download_watched_or_not(self):
        for env in ({}, {"FORGE_INTERACTIVE_DOWNLOADS": "1"}):
            with self.subTest(env=env):
                installs, _, consent = self.run_named_fetch(
                    self.settings_with(auto_download="ask",
                                       auto_download_acknowledged=True), env)
                self.assertEqual(installs, [])
                self.assertEqual(len(consent), 1)

    def run_gap_fill(self, st, env):
        installs = []

        def fake_install(plugin, version, premium, owned):
            installs.append(plugin)
            return True, f"installed {plugin}"

        missing = {"Filter": [{"plugin": "Valley", "module": "Feline",
                               "premium": False}]}
        cat = {"Valley": {"version": "2.4.5"}}
        out = io.StringIO()
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(patch, "entitlements_cached", return_value=set()), \
                mock.patch.object(patch, "install_module", side_effect=fake_install), \
                contextlib.redirect_stdout(out):
            fetched = patch.fill_capability_gaps(missing, cat, st)
        held = [line for line in out.getvalue().splitlines()
                if line.startswith(patch.DOWNLOAD_CONSENT_PREFIX)]
        return installs, fetched, held

    def test_the_gap_fill_holds_like_named_modules(self):
        # The preflight gap-fill is the second automatic download path.
        installs, fetched, held = self.run_gap_fill(
            self.settings_with(), {"FORGE_INTERACTIVE_DOWNLOADS": "1"})
        self.assertEqual(installs, [])
        self.assertEqual(fetched, [])
        self.assertEqual(len(held), 1)
        self.assertIn('"plugin": "Valley"', held[0])
        installs, fetched, held = self.run_gap_fill(self.settings_with(), {})
        self.assertEqual(installs, ["Valley"])
        self.assertEqual(held, [])

    def library_brief_under(self, st, env):
        cat = {"Valley": {"brand": "Valley", "name": "Valley", "premium": False}}
        with mock.patch.dict(os.environ, env, clear=True), \
                mock.patch.object(patch, "settings", return_value=st), \
                mock.patch.object(patch, "catalog", return_value=cat), \
                mock.patch.object(patch, "entitlements_cached", return_value=set()), \
                mock.patch.object(patch, "installable_here", return_value=True), \
                mock.patch.object(patch, "rack_library_token", return_value="tok"):
            return patch.library_brief("use valley", {})

    def test_the_model_is_not_promised_a_held_download(self):
        held = self.library_brief_under(self.settings_with(),
                                        {"FORGE_INTERACTIVE_DOWNLOADS": "1"})
        self.assertIn("waiting for the user's OK", held)
        self.assertNotIn("fetched automatically", held)
        free = self.library_brief_under(self.settings_with(), {})
        self.assertIn("fetched automatically", free)

    def paid_brief(self, prompt, *, installed=None, owned=(), **options):
        cat = {"ThoowRhythmicon": {"brand": "Thoow", "name": "Thoow Rhythmicon",
                                  "premium": True},
               "ThoowShapes": {"brand": "Thoow", "name": "Thoow Shapes"}}
        midx = {"ThoowRhythmicon": {"Rhythmicon": {"name": "Rhythmicon"}}}
        out = io.StringIO()
        with mock.patch.object(patch, "catalog", return_value=cat), \
                mock.patch.object(patch, "module_index", return_value=midx), \
                mock.patch.object(patch, "entitlements_cached", return_value=set(owned)), \
                mock.patch.object(patch, "installable_here", return_value=True), \
                mock.patch.object(patch, "rack_library_token", return_value=None), \
                mock.patch.object(patch, "settings", return_value=self.settings_with()), \
                mock.patch.object(patch, "_SAID_UNAVAILABLE", False), \
                mock.patch.object(patch, "install_module") as install, \
                contextlib.redirect_stdout(out):
            brief = patch.library_brief(prompt, installed or {}, **options)
            install.assert_not_called()
        return brief, out.getvalue()

    def test_rhythmic_prose_does_not_report_a_paid_maker(self):
        brief, note = self.paid_brief(
            "Build a self-playing stereo suspended chord with three continuous "
            "voices at D3, A3 and E4. Keep those pitches fixed, with no melody, "
            "rhythmic retriggering or external input.", mentions={})
        self.assertNotIn("### NOT available", brief)
        self.assertNotIn("Thoow", note)

    def test_affirmed_paid_maker_is_reported_but_excluded_maker_is_not(self):
        brief, note = self.paid_brief("Use @Thoow in this chord.")
        self.assertIn("### NOT available", brief)
        self.assertIn("Thoow is paid", note)

        brief, note = self.paid_brief("Build a chord without @Thoow.")
        self.assertNotIn("### NOT available", brief)
        self.assertNotIn("Thoow", note)

    def test_paid_module_is_reported_even_with_an_installed_sibling(self):
        for reference in ("ThoowRhythmicon/Rhythmicon", "@Rhythmicon"):
            with self.subTest(reference=reference):
                brief, note = self.paid_brief(
                    f"Use {reference} for the clock.", installed={"ThoowShapes": {}})
                unavailable = brief.split("### NOT available")[1]
                self.assertIn("Thoow Rhythmicon", unavailable)
                self.assertIn("Thoow Rhythmicon is paid", note)

    def test_removed_or_owned_module_has_no_paid_unavailable_notice(self):
        brief, note = self.paid_brief("Remove @Rhythmicon.")
        self.assertNotIn("### NOT available", brief)
        self.assertFalse(note)

        brief, note = self.paid_brief("Use @Rhythmicon.", owned={"ThoowRhythmicon"})
        self.assertIn("### Owned, not yet installed", brief)
        self.assertNotIn("### NOT available", brief)
        self.assertFalse(note)

    def test_the_new_values_are_writable(self):
        with tempfile.TemporaryDirectory() as home:
            path = os.path.join(home, "settings.json")
            with mock.patch.object(patch, "SETTINGS_PATH", path):
                patch.write_setting("auto_download", "ask")
                patch.write_setting("auto_download_acknowledged", True)
                with open(path, encoding="utf-8") as f:
                    written = json.load(f)
                self.assertEqual(written["auto_download"], "ask")
                self.assertIs(written["auto_download_acknowledged"], True)
                with self.assertRaises(SystemExit):
                    patch.write_setting("auto_download", "sometimes")
        self.assertIs(patch.SETTINGS_DEFAULTS["auto_download_acknowledged"], False)


if __name__ == "__main__":
    unittest.main()
