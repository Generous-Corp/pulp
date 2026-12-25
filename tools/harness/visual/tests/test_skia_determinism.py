"""B.0 visual determinism smoke tests."""

from __future__ import annotations

import hashlib
import json
import os
import sys
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[3]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.harness.visual import pins  # noqa: E402


# The renderer Vellum's gpu-runtime locks. Every macOS selector must resolve this
# archive, because gpu-runtime hashes it and its Dawn library at configure.
MIRROR_RENDERER = {
    "url": (
        "https://github.com/danielraffel/skia-builder/releases/download/"
        "chrome/m161-attested.3/skia-build-mac-universal-gpu-release.zip"
    ),
    "sha256": "e9ea44a53827884fea838ff6603e6a7203b4c9002855f5729f99d3b9fbbc92dc",
    "libdawn_combined_sha256": "dd3b0b925d35c05198e8a0b322cc8cd665c003b50a4072058d69796b67fdf060",
    "skia_builder_ref": "df27b46b562fa60f758735ab9296f15c0045e056",
    "built_dawn": "34b40be8613254ef6e726db2c1f856707f9fbfb5",
}


def _manifest_entry(name: str) -> dict:
    manifest = json.loads(
        (REPO_ROOT / "tools/deps/manifest.json").read_text(encoding="utf-8")
    )
    for dep in manifest["dependencies"]:
        if dep["name"] == name:
            return dep
    raise AssertionError(f"{name} missing from tools/deps/manifest.json")


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def test_visual_dependency_pins_match_manifest() -> None:
    skia = _manifest_entry("Skia")
    determinism = skia["determinism"]

    assert determinism["skia_branch"] == pins.SKIA_BRANCH
    assert determinism["skia_commit"] == pins.SKIA_COMMIT
    assert determinism["skia_builder_ref"] == pins.SKIA_BUILDER_REF
    assert determinism["skia_builder_fork"] == pins.SKIA_BUILDER_FORK
    assert determinism["skia_python_smoke_version"] == pins.SKIA_PYTHON_SMOKE_VERSION

    # Bind both source provenance and immutable published bytes. Either can
    # drift independently when a milestone branch or release is re-cut.
    for platform, expected_sha in pins.RELEASE_ASSET_SHA256.items():
        assert determinism["release_assets"][platform]["sha256"] == expected_sha


def _assert_renderer_archive_selection_matches_mirror(skia: dict) -> None:
    mirror = skia["vellum_mirror_renderer"]
    for field, expected in MIRROR_RENDERER.items():
        assert mirror[field] == expected
    determinism = skia["determinism"]
    assert determinism["skia_builder_ref"] == mirror["skia_builder_ref"]
    assert determinism["built_dawn"] == mirror["built_dawn"]
    for key in ("mac-arm64", "mac-universal", "mac-x86_64"):
        asset = determinism["release_assets"][key]
        assert asset["url"] == mirror["url"]
        assert asset["sha256"] == mirror["sha256"]


def test_renderer_archive_selection_matches_vellum_mirror() -> None:
    _assert_renderer_archive_selection_matches_mirror(_manifest_entry("Skia"))


@pytest.mark.parametrize("key", ["mac-arm64", "mac-universal", "mac-x86_64"])
def test_renderer_selection_rejects_shipped_digest_drift(key: str) -> None:
    skia = json.loads(json.dumps(_manifest_entry("Skia")))
    skia["determinism"]["release_assets"][key]["sha256"] = "0" * 64
    with pytest.raises(AssertionError):
        _assert_renderer_archive_selection_matches_mirror(skia)


def test_renderer_selection_rejects_mirror_digest_drift() -> None:
    skia = json.loads(json.dumps(_manifest_entry("Skia")))
    skia["vellum_mirror_renderer"]["sha256"] = "0" * 64
    with pytest.raises(AssertionError):
        _assert_renderer_archive_selection_matches_mirror(skia)


@pytest.mark.parametrize(
    ("platform", "archive", "sha256"),
    [
        (
            "linux-x64",
            "skia-build-linux-x64-gpu-release.zip",
            "160e69ee2e39e7ad1cdd538564cc5625c08fdb28f160fa4bf27a209846bc35fd",
        ),
        (
            "linux-arm64",
            "skia-build-linux-arm64-gpu-release.zip",
            "28bb03d51d36288418de67f93c48e8102bbd0127b29bd8b2e7dc81d32c71388c",
        ),
        (
            "windows-x64",
            "skia-build-win-x64-gpu-release.zip",
            "57436033c670e1fe42155046e16cc2c1e40bb59ffbb9b8ddad1770ac96753883",
        ),
        (
            "windows-arm64",
            "skia-build-win-arm64-gpu-release.zip",
            "e0c9cd3f7cd96adebee32e4ea02e89a5028be66e62d96a4fce0c79c2e68a8d87",
        ),
        (
            "android-arm64-v8a",
            "skia-build-android-arm64-v8a-gpu-release.zip",
            "3937ef24b187020a5dfa46fea6c0412b7c11eb277d32676a607afee543039d65",
        ),
        (
            "android-x86_64",
            "skia-build-android-x86_64-gpu-release.zip",
            "a912b1b6c70b5acdc8220834940a918f9ccf199b7645d5e3aa739b44844c9162",
        ),
    ],
)
def test_renderer_archive_selection_matches_pinned_urls_and_digests(monkeypatch, platform, archive, sha256):
    from tools.scripts.fetch_skia_for_release import manifest_asset

    monkeypatch.chdir(REPO_ROOT)
    _, asset = manifest_asset(platform)
    assert asset is not None
    assert asset["url"] == (
        f"{pins.SKIA_BUILDER_FORK}/releases/download/chrome/m161-attested.3/{archive}"
    )
    assert asset["sha256"] == sha256


def test_bundled_font_hashes_are_stable() -> None:
    for relpath, expected_sha in pins.FONT_SHA256.items():
        assert _sha256(REPO_ROOT / relpath) == expected_sha


def _import_locked_skia():
    try:
        import skia  # type: ignore[import-not-found]
    except ImportError as exc:
        if os.environ.get("PULP_VISUAL_REQUIRE_SKIA") == "1":
            raise AssertionError(
                "skia-python is required in this environment but could not "
                f"be imported ({exc}); install skia-python=="
                f"{pins.SKIA_PYTHON_SMOKE_VERSION} and its platform runtime "
                "libraries"
            ) from exc
        pytest.skip(
            "locked skia-python smoke dependency unavailable "
            f"({exc}); install skia-python=="
            f"{pins.SKIA_PYTHON_SMOKE_VERSION} with its platform runtime "
            "libraries or run ci/visual-harness.Dockerfile"
        )

    actual_version = getattr(skia, "__version__", None)
    if actual_version != pins.SKIA_PYTHON_SMOKE_VERSION:
        raise AssertionError(
            "wrong skia-python version for deterministic smoke: "
            f"expected {pins.SKIA_PYTHON_SMOKE_VERSION}, got {actual_version!r}"
        )
    return skia


def _render_picture_png(skia) -> bytes:
    width = 96
    height = 96
    recorder = skia.PictureRecorder()
    canvas = recorder.beginRecording(skia.Rect.MakeWH(width, height))

    canvas.clear(skia.ColorWHITE)

    fill = skia.Paint(AntiAlias=False)
    fill.setColor(skia.ColorSetARGB(255, 30, 96, 180))
    canvas.drawRect(skia.Rect.MakeXYWH(8, 10, 48, 34), fill)

    accent = skia.Paint(AntiAlias=True)
    accent.setColor(skia.ColorSetARGB(224, 245, 176, 47))
    canvas.drawCircle(62, 58, 18, accent)

    stroke = skia.Paint(AntiAlias=False, Style=skia.Paint.kStroke_Style)
    stroke.setColor(skia.ColorSetARGB(255, 20, 24, 31))
    stroke.setStrokeWidth(3)
    path = skia.Path()
    path.moveTo(12, 82)
    path.lineTo(84, 18)
    canvas.drawPath(path, stroke)

    picture = recorder.finishRecordingAsPicture()

    surface = skia.Surface(width, height)
    surface_canvas = surface.getCanvas()
    surface_canvas.clear(skia.ColorTRANSPARENT)
    surface_canvas.drawPicture(picture)
    image = surface.makeImageSnapshot()
    data = image.encodeToData(skia.kPNG, 100)
    return bytes(data)


def test_skia_picture_renders_byte_identical_twice() -> None:
    skia = _import_locked_skia()

    first = _render_picture_png(skia)
    second = _render_picture_png(skia)

    assert first == second
    assert hashlib.sha256(first).hexdigest() == hashlib.sha256(second).hexdigest()
