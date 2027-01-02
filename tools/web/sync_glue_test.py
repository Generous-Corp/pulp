#!/usr/bin/env python3
"""Byte-parity and nonmutating check-mode tests for sync_glue.py."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


SCRIPT = Path(__file__).resolve().with_name("sync_glue.py")
SOURCE = Path("core/format/src/wasm")
VENDORED = Path("packages/pulp-web-player/src/vendor/pulp-wasm")
FILES = {
    "wam-plugin.js": b"export const plugin = 1;\n",
    "wam-processor.js": b"export const processor = 2;\n",
    "wam-runtime.mjs": b"export const runtime = 3;\r\n",
}


def run_checker(root: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "tools/web/sync_glue.py", *args],
        cwd=root, text=True, encoding="utf-8", capture_output=True, check=False,
    )


with tempfile.TemporaryDirectory(prefix="sync-glue-test-") as temporary:
    root = Path(temporary)
    for folder in (SOURCE, VENDORED, Path("tools/web")):
        (root / folder).mkdir(parents=True)
    shutil.copyfile(SCRIPT, root / "tools/web/sync_glue.py")
    for name, data in FILES.items():
        (root / SOURCE / name).write_bytes(data)
        (root / VENDORED / name).write_bytes(data)

    result = run_checker(root)
    assert result.returncode == 0, result.stderr
    assert "in sync (3 files)" in result.stdout

    plugin = root / VENDORED / "wam-plugin.js"
    plugin.write_bytes(FILES["wam-plugin.js"].replace(b"\n", b"\r\n", 1))
    before = {name: (root / VENDORED / name).read_bytes() for name in FILES}
    result = run_checker(root)
    assert result.returncode == 1, result.stdout
    assert "wam-plugin.js: first differing byte" in result.stderr
    assert "canonical 0x0a, vendored 0x0d" in result.stderr
    assert "python3 tools/web/sync_glue.py --write" in result.stderr
    assert before == {name: (root / VENDORED / name).read_bytes() for name in FILES}

    plugin.write_bytes(FILES["wam-plugin.js"])
    processor = root / VENDORED / "wam-processor.js"
    processor.write_bytes(FILES["wam-processor.js"].replace(b"= 2", b"= 9"))
    before = {name: (root / VENDORED / name).read_bytes() for name in FILES}
    result = run_checker(root)
    assert result.returncode == 1, result.stdout
    assert "wam-processor.js: first differing byte" in result.stderr
    assert before == {name: (root / VENDORED / name).read_bytes() for name in FILES}

    plugin.write_bytes(FILES["wam-plugin.js"].replace(b"\n", b"\r\n", 1))
    (root / VENDORED / "wam-runtime.mjs").write_bytes(FILES["wam-runtime.mjs"].replace(b"\r\n", b"\n"))
    result = run_checker(root, "--write")
    assert result.returncode == 0, result.stderr
    assert "in sync (3 files)" in result.stdout
    assert all((root / VENDORED / name).read_bytes() == data for name, data in FILES.items())

print("sync_glue.py byte-parity checks passed")
