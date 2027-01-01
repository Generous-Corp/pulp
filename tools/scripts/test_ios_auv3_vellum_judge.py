#!/usr/bin/env python3
"""What the iOS AUv3 editor proof accepts and refuses. Needs no simulator and no Xcode."""

from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_ios_auv3_vellum_simulator as proof  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
GOOD = "\n".join(proof.PASSED)
SYMBOLS = "\n".join(f"0000000100000000 t {name}" for name in (
    *proof.ONE_COPY.values(), "__ZN6vellum6canvas6Canvas4saveEv", "__ZN6vellum6render13IOSRenderLoop4stopEv",
)) + "\n                 U _malloc\n"
LIBRARIES = "".join(f" /sdk/lib/libvellum-mirror-{name}-39b1.a" for name in ("view-core", "canvas", "render-2d"))


class JudgeTests(unittest.TestCase):
    def refused(self, reason: str, name: str, status: int, log: str) -> None:
        with self.assertRaisesRegex(proof.ProofError, reason):
            proof.judge(name, status, log)

    def test_the_good_build_needs_every_line_and_a_passing_test(self) -> None:
        proof.judge("good", 0, GOOD)
        self.refused("exit 65", "good", 65, GOOD)
        self.refused("exit 0", "good", 0, GOOD + "\nPROOF-FAIL editor-blank")
        for line in proof.PASSED:
            with self.subTest(missing=line):
                self.refused("not printed", "good", 0, GOOD.replace(line, ""))

    def test_the_editor_must_be_drawn_again_after_it_is_reopened(self) -> None:
        self.assertIn("PROOF editor-drawn: editor-reopened", proof.PASSED)
        swift = (ROOT / "test/ios/auv3_vellum_ui/EditorProof.swift").read_text(encoding="utf-8")
        for picture in ("editor-initial", "editor-landscape", "editor-reopened"):
            self.assertIn(f'"{picture}"', swift)

    def test_a_broken_build_must_fail_for_its_own_reason(self) -> None:
        for name, (_, required, forbidden) in proof.BROKEN.items():
            with self.subTest(name=name):
                proof.judge(name, 65, required)
                self.refused("proves nothing", name, 0, required)
                self.refused("another reason", name, 65, "the simulator did not start")
                self.refused("another reason", name, 65, f"{required}\n{forbidden}")


class SourceTests(unittest.TestCase):
    def test_each_broken_build_adds_its_line_once_after_the_anchor(self) -> None:
        text = (ROOT / proof.VIEW).read_text(encoding="utf-8")
        for name, (line, _, _) in proof.BROKEN.items():
            self.assertEqual(proof.break_source(text, name).replace(proof.ANCHOR + line, proof.ANCHOR), text)
        for changed in (text.replace(proof.ANCHOR, ""), text + proof.ANCHOR):
            with self.assertRaisesRegex(proof.ProofError, "no longer has the one line"):
                proof.break_source(changed, "blank-editor")

    def test_a_broken_build_compiles_a_copy_and_leaves_the_checkout_and_project_alone(self) -> None:
        source = ROOT / proof.VIEW
        entry = (f"\t\tAB12 /* {source} */ = {{isa = PBXFileReference; name = {source.name}; "
                 f"path = {proof.VIEW}; sourceTree = SOURCE_ROOT; }};\n")
        other = "\t\tCD34 /* /a/other.mm */ = {isa = PBXFileReference; path = other.mm; sourceTree = SOURCE_ROOT; };\n"
        before = source.read_bytes()
        with tempfile.TemporaryDirectory() as temporary:
            build, output = Path(temporary) / "build", Path(temporary) / "output"
            project = build / "Pulp.xcodeproj/project.pbxproj"
            project.parent.mkdir(parents=True)
            output.mkdir()
            project.write_text(entry + other, encoding="utf-8")
            seen = []

            def fail(self: proof.Proof, name: str) -> Path:
                seen.append(project.read_text(encoding="utf-8"))
                raise proof.ProofError("the build failed")

            with mock.patch.object(proof.Proof, "build_app", fail), self.assertRaisesRegex(proof.ProofError, "build failed"):
                proof.Proof(build, output).build_copy(
                    "blank-editor", lambda text: proof.break_source(text, "blank-editor"))
            copy = output / f"blank-editor-{source.name}"
            self.assertIn(f'path = "{copy}"; sourceTree = "<absolute>";', seen[0])
            self.assertIn(other, seen[0])
            self.assertIn(proof.BROKEN["blank-editor"][0], copy.read_text(encoding="utf-8"))
            self.assertNotIn('"au_v3_contract_view.h"', copy.read_text(encoding="utf-8"))
            self.assertEqual(project.read_text(encoding="utf-8"), entry + other)
        self.assertEqual(source.read_bytes(), before)
        with self.assertRaisesRegex(proof.ProofError, "does not compile"):
            proof.swap_source(other, source, Path("/copy.mm"))

    def test_the_touch_log_still_finds_its_place(self) -> None:
        text = (ROOT / proof.VIEW).read_text(encoding="utf-8")
        self.assertEqual(proof.log_touches(text).replace(proof.TOUCH_LOG, ""), text)

    def test_the_order_test_can_still_remove_the_guard_it_is_for(self) -> None:
        self.assertEqual((ROOT / proof.CONTROLLER).read_text(encoding="utf-8").count(proof.VIEW_GUARD), 1)


class SymbolTests(unittest.TestCase):
    def test_only_vellum_draws(self) -> None:
        for layer in proof.DRAWING:
            with self.subTest(layer=layer):
                with self.assertRaisesRegex(proof.ProofError, f"pulp::{layer}: 1 symbols"):
                    proof.count_copies(SYMBOLS + f"01 t __ZNK4pulp{len(layer)}{layer}4Some4nameEv\n")
                without = "".join(line for line in SYMBOLS.splitlines(keepends=True) if f"{len(layer)}{layer}" not in line)
                with self.assertRaisesRegex(proof.ProofError, f"vellum::{layer}: 0 symbols"):
                    proof.count_copies(without)
        proof.check_libraries(LIBRARIES + " /build/libpulp-format-core.a /build/libpulp-vellum.a")
        for bad in (LIBRARIES + " /build/libpulp-view.a", LIBRARIES + " /build/libpulp-canvas.a",
                    LIBRARIES + " /build/libpulp-render.a", LIBRARIES.replace("canvas", "other"), ""):
            with self.subTest(libraries=bad), self.assertRaisesRegex(proof.ProofError, "Vellum's libraries"):
                proof.check_libraries(bad)

    def test_an_error_of_the_extension_is_refused(self) -> None:
        proof.check_log("09:00:21 Df PulpSineSynth [pulp:info] AU iOS: contract editor attached at 320x302")
        with self.assertRaisesRegex(proof.ProofError, "no contract editor factory"):
            proof.check_log("09:00:21 E PulpSineSynth [pulp:error] AU iOS: no contract editor factory was provided")

    def test_one_copy_of_each_library(self) -> None:
        proof.count_copies(SYMBOLS)
        for what, symbol in proof.ONE_COPY.items():
            with self.subTest(library=what):
                for count, changed in ((0, SYMBOLS.replace(symbol, "_other")), (2, SYMBOLS + f"01 t {symbol}\n"),
                                       (0, SYMBOLS.replace(f"0000000100000000 t {symbol}", f"                 U {symbol}"))):
                    with self.assertRaisesRegex(proof.ProofError, f"{what}: {count} copies"):
                        proof.count_copies(changed)


class PictureTests(unittest.TestCase):
    def test_every_uploaded_picture_must_exist_and_hold_something(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            for name in proof.PICTURES:
                with self.assertRaisesRegex(proof.ProofError, name):
                    proof.check_pictures(Path(folder))
                (Path(folder) / f"{name}.png").write_bytes(b"png")
            proof.check_pictures(Path(folder))
            (Path(folder) / f"{proof.PICTURES[0]}.png").write_bytes(b"")
            with self.assertRaisesRegex(proof.ProofError, proof.PICTURES[0]):
                proof.check_pictures(Path(folder))


class SimulatorTests(unittest.TestCase):
    @staticmethod
    def runtime(version: str, *devices: str, **changes: object) -> dict:
        return {"identifier": "com.apple.CoreSimulator.SimRuntime.iOS-" + version.replace(".", "-"), "version": version,
                "isAvailable": True, "platform": "iOS",
                "supportedDeviceTypes": [{"name": name, "identifier": name} for name in devices], **changes}

    def test_the_newest_usable_runtime_with_an_ipad_is_taken(self) -> None:
        rows = [self.runtime("9.3", "iPad Air"), self.runtime("26.1", "iPhone 17", "iPad Pro"),
                self.runtime("26.2", "iPad Pro", isAvailable=False), self.runtime("27.0", "iPhone 17"),
                self.runtime("28.0", "iPad Pro", platform="watchOS")]
        self.assertEqual(proof.pick_simulator({"runtimes": rows}), (rows[1]["identifier"], "iPad Pro"))
        for none in ([], rows[2:]):
            with self.assertRaisesRegex(proof.ProofError, "no installed iOS simulator"):
                proof.pick_simulator({"runtimes": none})


if __name__ == "__main__":
    unittest.main()
