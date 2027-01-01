#!/usr/bin/env python3
"""Prove in a simulator that the iOS AUv3 example shows its Vellum editor and takes touches.

test/ios/auv3_vellum_ui taps and drags inside the extension's editor and reads the parameter back from the host app.
The same test must then refuse two builds that compile a copy of the editor's view with one line added: one hides the
editor, one ignores touches. It also checks that only Vellum's libraries draw in the extension, and runs
test/ios/auv3_vellum_ui/controller_order.mm. It needs a Mac on which a simulator may run.
"""

from __future__ import annotations

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
VIEW = "core/format/src/au_v3_contract_view.mm"
UI_TEST = "test/ios/auv3_vellum_ui/EditorProof.xcodeproj"
APP_ID = "com.pulp.examples.sinesynth.host"
TOUCH_TEST = "EditorProof/EditorProof/testDragInTheEditorChangesTheParameter"
# The view opens every contract editor on iOS; this line runs once when it is made.
ANCHOR = "    view->_resizeRequest = [resizeRequest copy];\n"
# What is added to the source, and the lines the test must then print and must not print.
BROKEN = {
    "blank-editor": ("    view.hidden = YES;\n", "PROOF-FAIL editor-blank", "PROOF editor-drawn"),
    "ignored-touch": ("    view.userInteractionEnabled = NO;\n", "PROOF-FAIL parameter-unchanged", "PROOF parameter-changed"),
}
PASSED = ("PROOF editor-drawn: editor-initial", "PROOF parameter-changed", "PROOF editor-redrawn",
          "PROOF editor-drawn: editor-landscape", "PROOF editor-drawn: editor-reopened")
CONTROLLER = "integrations/legacy-platform-hosts/ios/src/au_view_controller_ios.mm"
ORDER_TEST = "test/ios/auv3_vellum_ui/controller_order.mm"
ORDER_PASSED = "PROOF controller-order: one editor in both orders"
# The guard without which the order test must fail.
VIEW_GUARD = "    if (!self.isViewLoaded) {\n"
# One symbol that each library defines once. A second copy adds a second one, also when it is hidden.
ONE_COPY = {
    "Vellum's view layer": r"__ZN6vellum4view4ViewC1Ev",
    "Skia": r"__ZN8SkCanvasC1ERK8SkBitmap",
    "Dawn": r"__ZN4dawn6native12InstanceBase6CreateEPKNS0_18InstanceDescriptorE",
}


# What draws, and so must be Vellum's: Pulp has the same three layers under its own namespace and library names.
DRAWING = ("view", "canvas", "render")
# Added to a copy of the view after a failed touch test: it says where the touches arrived.
TOUCH_ANCHOR = "- (void)layoutSubviews {\n"
TOUCH_LOG = """- (UIView*)hitTest:(CGPoint)point withEvent:(UIEvent*)event {
    UIView* hit = [super hitTest:point withEvent:event];
    NSLog(@"PROOF-TOUCH at %@ in %@ reaches %@", NSStringFromCGPoint(point), NSStringFromCGRect(self.bounds), hit);
    return hit;
}

"""


PICTURES = ("editor-initial", "editor-landscape", "editor-reopened")


def check_pictures(folder: Path) -> None:
    """The UI test must have written the pictures that the workflow uploads."""
    missing = [name for name in PICTURES
               if not (folder / f"{name}.png").is_file() or not (folder / f"{name}.png").stat().st_size]
    if missing:
        raise ProofError(f"the UI test wrote no picture for {', '.join(missing)}")


class ProofError(RuntimeError):
    pass


def break_source(text: str, name: str) -> str:
    if text.count(ANCHOR) != 1:
        raise ProofError(f"{VIEW} no longer has the one line that the {name} build changes")
    return text.replace(ANCHOR, ANCHOR + BROKEN[name][0])


def swap_source(project: str, source: Path, copy: Path) -> str:
    """The generated Xcode project text, compiling ``copy`` in place of ``source``."""
    lines, found = project.splitlines(keepends=True), 0
    for index, line in enumerate(lines):
        if "isa = PBXFileReference" in line and f"/{source.name} " in line:
            path = re.search(r'; path = ("[^"]*"|[^;]*);.*sourceTree = ("[^"]*"|[^;]*);', line)
            if path is None:
                raise ProofError(f"cannot read the Xcode project's entry for {source.name}")
            line = line.replace(f"; path = {path[1]};", f'; path = "{copy}";')
            lines[index] = line.replace(f"sourceTree = {path[2]};", 'sourceTree = "<absolute>";')
            found += 1
    if not found:
        raise ProofError(f"the Xcode project does not compile {source.name}")
    return "".join(lines)


def log_touches(text: str) -> str:
    if text.count(TOUCH_ANCHOR) != 1:
        raise ProofError(f"{VIEW} no longer has the one place for the touch log")
    return text.replace(TOUCH_ANCHOR, TOUCH_LOG + TOUCH_ANCHOR)


def check_libraries(build_log: str) -> None:
    """Refuse an extension that links a drawing library of Pulp's, or none of Vellum's."""
    linked = set(re.findall(r"/lib([\w.+-]+)\.a\b", build_log))
    pulp = sorted(name for name in linked if re.match(r"pulp-(view|canvas|render)", name))
    missing = [layer for layer in DRAWING if not any(name.startswith(f"vellum-mirror-{layer}") for name in linked)]
    if pulp or missing:
        raise ProofError(f"the drawing must come from Vellum's libraries; Pulp's linked: {pulp}, Vellum's missing: {missing}")


def check_log(log: str) -> None:
    """The extension must open its editor without reporting an error."""
    errors = sorted({line[line.index("[pulp:error]"):] for line in log.splitlines() if "[pulp:error]" in line})
    if errors:
        raise ProofError("the extension reported: " + "; ".join(errors))


def count_copies(symbols: str) -> None:
    """Refuse an extension whose defined symbols show a drawing layer of Pulp's, or not one copy of each library."""
    names = Counter(fields[2] for fields in map(str.split, symbols.splitlines())
                    if len(fields) == 3 and fields[1] in "TtSsDdBb")
    problems = [f"{what}: {names[symbol]} copies" for what, symbol in ONE_COPY.items() if names[symbol] != 1]
    for layer in DRAWING:
        for owner, wanted in (("pulp", False), ("vellum", True)):
            found = sum(count for name, count in names.items() if f"{len(owner)}{owner}{len(layer)}{layer}" in name)
            if bool(found) != wanted:
                problems.append(f"{owner}::{layer}: {found} symbols")
    if problems:
        raise ProofError("the extension must draw with one Vellum, one Skia and one Dawn; found " + "; ".join(problems))


def judge(name: str, status: int, log: str) -> None:
    """Accept only the outcome this build must have, for the reason it must have it."""
    if name == "good":
        missing = [line for line in PASSED if line not in log]
        if status or missing or "PROOF-FAIL" in log:
            raise ProofError(f"the editor proof failed (exit {status}; not printed: {missing})")
        return
    _, required, forbidden = BROKEN[name]
    if not status:
        raise ProofError(f"the test passed on the {name} build, so it proves nothing")
    if required not in log or forbidden in log:
        raise ProofError(f"the {name} build failed for another reason than '{required}'")


def pick_simulator(runtimes: dict, wanted: str = "iPad") -> tuple[str, str]:
    """The newest installed iOS runtime and an iPad that it supports."""
    found = [row for row in runtimes["runtimes"] if row.get("isAvailable") and row.get("platform", "iOS") == "iOS"
             and row["identifier"].startswith("com.apple.CoreSimulator.SimRuntime.iOS-")]
    for runtime in sorted(found, key=lambda row: tuple(map(int, row["version"].split("."))), reverse=True):
        for device in runtime.get("supportedDeviceTypes", []):
            if device["name"].startswith(wanted):
                return runtime["identifier"], device["identifier"]
    raise ProofError(f"no installed iOS simulator runtime supports an {wanted}")


class Proof:
    def __init__(self, build: Path, output: Path) -> None:
        self.build, self.output = build, output
        self.stamp = build / "AUv3" / "PulpSineSynth_HostApp_hostapp_embed.stamp"
        self.products = output.parent / f"{output.name}-ui-test"

    def run(self, log: str, *command: str, check: bool = True, env: dict | None = None) -> tuple[int, str]:
        print("+", " ".join(command), flush=True)
        path = self.output / log
        with path.open("w", encoding="utf-8") as stream:
            status = subprocess.run(command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT,
                                    env={**os.environ, **(env or {})}).returncode
        text = path.read_text(encoding="utf-8", errors="replace")
        if check and status:
            errors = [line for line in text.splitlines() if re.search(r"error:|Undefined symbols|BUILD FAILED", line)]
            raise ProofError(f"{log}: exit {status}\n" + "\n".join((errors or text.splitlines())[-40:]))
        return status, text

    def build_app(self, name: str) -> Path:
        """Build the host app and put the extension into it, which is the _Embed target's work."""
        self.stamp.unlink(missing_ok=True)
        self.run(f"build-{name}.log", "xcodebuild", "-project", str(self.build / "Pulp.xcodeproj"),
                 "-target", "PulpSineSynth_HostApp_Embed", "-configuration", "Release", "-sdk", "iphonesimulator",
                 "-arch", "arm64", "CODE_SIGN_IDENTITY=-", "build")
        products = self.build / "AUv3" / "Release"
        built, embedded = (folder / "PulpSineSynth.appex" / "PulpSineSynth"
                           for folder in (products, products / "PulpSineSynth.app" / "PlugIns"))
        if not embedded.is_file() or embedded.read_bytes() != built.read_bytes():
            raise ProofError(f"the host app does not carry the extension that the {name} build made")
        return products / "PulpSineSynth.app"

    def build_copy(self, name: str, change) -> Path:
        """Build with a changed copy of the view; the checkout stays as it is."""
        source, project = ROOT / VIEW, self.build / "Pulp.xcodeproj" / "project.pbxproj"
        copy = self.output / f"{name}-{source.name}"
        text = change(source.read_text(encoding="utf-8"))
        copy.write_text(text.replace('#include "au_v3_contract_view.h"', f'#include "{source.parent}/au_v3_contract_view.h"'),
                        encoding="utf-8")
        original = project.read_text(encoding="utf-8")
        try:
            project.write_text(swap_source(original, source, copy), encoding="utf-8")
            return self.build_app(name)
        finally:
            project.write_text(original, encoding="utf-8")

    def controller_order(self, device: str) -> None:
        """The view controller opens one editor, whichever comes first: the audio unit or the view."""
        source = (ROOT / CONTROLLER).read_text(encoding="utf-8")
        if source.count(VIEW_GUARD) != 1:
            raise ProofError(f"{CONTROLLER} no longer has the one guard that the order test removes")
        # Empty headers are enough: the controller source declares PulpAUViewController itself,
        # and the order test, which includes that source, declares the rest.
        headers = self.output / "empty-headers"
        for header in re.findall(r'^#(?:include|import) [<"]((?:pulp/|au_)[^>"]+)[>"]', source, re.M):
            (headers / header).parent.mkdir(parents=True, exist_ok=True)
            (headers / header).touch()
        for name, text in (("order-good", source),
                           ("order-no-guard", source.replace(VIEW_GUARD, "    if (false) {\n"))):
            copy, program = self.output / f"{name}.mm", self.output / name
            copy.write_text(text, encoding="utf-8")
            self.run(f"build-{name}.log", "xcrun", "--sdk", "iphonesimulator", "clang++", "-std=c++20", "-fno-objc-arc",
                     "-target", "arm64-apple-ios16.4-simulator", "-I", str(headers), f'-DCONTROLLER_SOURCE="{copy}"',
                     "-framework", "UIKit", "-framework", "Foundation", "-framework", "AudioToolbox",
                     "-framework", "AVFoundation", "-framework", "CoreAudioKit", str(ROOT / ORDER_TEST), "-o", str(program))
            status, log = self.run(f"{name}.log", "xcrun", "simctl", "spawn", device, str(program), check=False)
            print(f"  {name}: exit {status}: {log.strip()}", flush=True)
            if name == "order-good" and (status or ORDER_PASSED not in log):
                raise ProofError("the view controller does not open exactly one editor in both orders")
            if name == "order-no-guard" and (not status or "PROOF-FAIL controller-order" not in log):
                raise ProofError("the order test passed without the guard it is for, so it proves nothing")

    def test(self, name: str, device: str, *only: str) -> tuple[int, str]:
        pictures = self.output / name
        pictures.mkdir(exist_ok=True)
        # xcodebuild hands TEST_RUNNER_PROOF_DIR to the test as PROOF_DIR.
        return self.run(f"test-{name}.log", "xcodebuild", "test-without-building", "-project", UI_TEST, "-scheme", "EditorProof",
                        "-derivedDataPath", str(self.products), "-destination", f"id={device}",
                        "-resultBundlePath", str(self.output / f"{name}.xcresult"),
                        *(f"-only-testing:{test}" for test in only),
                        check=False, env={"TEST_RUNNER_PROOF_DIR": str(pictures)})

    def extension_log(self, device: str, name: str) -> str:
        return self.run(name, "xcrun", "simctl", "spawn", device, "log", "show", "--last", "30m", "--style", "compact",
                        "--predicate", 'process CONTAINS "PulpSineSynth"', check=False)[1]

    def explain_touches(self, device: str) -> None:
        """After a drag without effect: say where the extension's view received the touches."""
        app = self.build_copy("touch-log", log_touches)
        self.run("uninstall-touch-log.log", "xcrun", "simctl", "uninstall", device, APP_ID)
        self.run("install-touch-log.log", "xcrun", "simctl", "install", device, str(app))
        self.test("touch-log", device, TOUCH_TEST)
        lines = [line[line.index("PROOF-TOUCH"):] for line in self.extension_log(device, "touches.log").splitlines()
                 if "PROOF-TOUCH" in line]
        print(f"  touches that reached the editor's view: {len(lines)}")
        print("\n".join(f"  {line}" for line in lines[:40]), flush=True)

    def all(self) -> None:
        self.run("configure.log", "cmake", "-S", ".", "-B", str(self.build), "-G", "Xcode", "-DCMAKE_SYSTEM_NAME=iOS",
                 "-DCMAKE_OSX_SYSROOT=iphonesimulator", "-DCMAKE_OSX_ARCHITECTURES=arm64", "-DCMAKE_OSX_DEPLOYMENT_TARGET=16.4",
                 "-DPULP_ENABLE_PULP_VELLUM=ON", "-DPULP_VELLUM=pinned", "-DPULP_BUILD_EXAMPLES=ON", "-DPULP_BUILD_TESTS=OFF")
        app = self.build_app("good")
        count_copies(self.run("symbols.log", "xcrun", "nm", str(app / "PlugIns/PulpSineSynth.appex/PulpSineSynth"))[1])
        check_libraries((self.output / "build-good.log").read_text(encoding="utf-8", errors="replace"))
        print("good: drawn by one Vellum, one Skia and one Dawn; nothing of Pulp's view, canvas or render", flush=True)
        self.run("build-ui-test.log", "xcodebuild", "build-for-testing", "-project", UI_TEST, "-scheme", "EditorProof",
                 "-derivedDataPath", str(self.products), "-destination", "generic/platform=iOS Simulator", "ARCHS=arm64")
        runtime, kind = pick_simulator(json.loads(subprocess.check_output(["xcrun", "simctl", "list", "runtimes", "-j"])))
        device = subprocess.check_output(["xcrun", "simctl", "create", "Pulp AUv3 proof", kind, runtime],
                                         text=True, encoding="utf-8").strip()
        print(f"simulator {runtime} {kind}", flush=True)
        try:
            self.run("boot.log", "xcrun", "simctl", "bootstatus", device, "-b")
            self.controller_order(device)
            for name in ("good", *BROKEN):
                if name != "good":
                    app = self.build_copy(name, lambda text, name=name: break_source(text, name))
                    self.run(f"uninstall-{name}.log", "xcrun", "simctl", "uninstall", device, APP_ID)
                self.run(f"install-{name}.log", "xcrun", "simctl", "install", device, str(app))
                # The controls run the one test they must fail.
                status, log = self.test(name, device, *(() if name == "good" else (TOUCH_TEST,)))
                for line in log.splitlines():
                    if "PROOF" in line:
                        print(f"  {name}: {line.strip()}", flush=True)
                if name == "good" and "PROOF-FAIL parameter-unchanged" in log:
                    self.explain_touches(device)
                judge(name, status, log)
                if name == "good":
                    check_log(self.extension_log(device, "extension-good.log"))
                    check_pictures(self.output / name)
                print(f"{name}: as expected", flush=True)
        finally:
            self.extension_log(device, "extension.log")
            for action in ("shutdown", "delete"):
                self.run(f"{action}.log", "xcrun", "simctl", action, device, check=False)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build-ios-auv3-proof")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "ios-auv3-proof")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    if output.exists():
        print(f"iOS AUv3 proof: {output} exists; name another --output-dir or remove it", file=sys.stderr)
        return 2
    output.mkdir(parents=True)
    try:
        Proof(args.build_dir.resolve(), output).all()
    except ProofError as error:
        print(f"iOS AUv3 proof: {error}", file=sys.stderr)
        return 1
    print("iOS AUv3 proof: the editor draws, takes touches and comes back; every broken build was refused")
    return 0


if __name__ == "__main__":
    sys.exit(main())
