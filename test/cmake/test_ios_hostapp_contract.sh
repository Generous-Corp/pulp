#!/usr/bin/env bash
# Fast source contract checks for the shared iOS AUv3 HostApp.
set -euo pipefail
root="${1:-}"
if [[ -z "${root}" ]]; then
    echo "usage: $0 <pulp-source-dir>" >&2
    exit 2
fi
python3 - "${root}" <<'PY'
from pathlib import Path
import sys
import xml.etree.ElementTree as ET

root = Path(sys.argv[1])
source = (root / "templates/ios-auv3/HostApp/ContentView.swift").read_text()
start = source.index("    func discover() {")
brace = source.index("{", start)
depth = 0
end = None
for i in range(brace, len(source)):
    if source[i] == "{":
        depth += 1
    elif source[i] == "}":
        depth -= 1
        if depth == 0:
            end = i
            break
if end is None:
    raise SystemExit("FAIL: could not parse PulpAUv3Host.discover()")
discover = source[start:end + 1]
code_only = "\n".join(line.split("//", 1)[0] for line in discover.splitlines())
if "inputNode" in code_only:
    raise SystemExit("FAIL: PulpAUv3Host.discover() touches AVAudioEngine.inputNode")
playback = source[source.index("    func toggle() {"):]
if "engine.inputNode" not in playback:
    raise SystemExit("FAIL: playback path no longer connects an effect input bus")

plist = root / "templates/ios-auv3/HostApp/Info.plist.in"
ET.parse(plist)
plist_text = plist.read_text()
for key in ("UIApplicationSceneManifest", "UISceneConfigurations", "UIWindowSceneSessionRoleApplication"):
    if f"<key>{key}</key>" not in plist_text:
        raise SystemExit(f"FAIL: HostApp Info.plist.in lacks {key}")

examples = sorted((root / "examples").glob("ios-auv3-*/CMakeLists.txt"))
for example in examples:
    text = example.read_text()
    if "pulp_add_ios_host_app(" in text and "PulpIosHostApp.cmake" not in (root / "tools/cmake/PulpIosHostApp.cmake").read_text():
        raise SystemExit(f"FAIL: {example} does not use the scene-manifest-enforcing HostApp helper")
print(f"ios_hostapp_contract_verified={len(examples)} examples")
PY
