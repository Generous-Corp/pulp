"""Decide which retained render sources the deletion inventory may release.

core/render keeps GPU-pass, WGSL and renderer3d sources after the 2D renderer
leaves. Each group is released only when the checkout's own CMake shows the
migration happened, so a file added to the tree cannot release it:

- GPU pass: no CMake file builds a GPU-pass source from core/render.
- WGSL: no CMake file builds a WGSL source from core/render, and one outside
  core/render does (the relocated Pulp-kept target).
- renderer3d: both of the above hold, core/render builds no renderer3d library
  source, and every probe target links pulp-vellum-renderer3d and not the
  legacy renderer.

A CMake file the lexer cannot parse is not evidence of absence: when its text
names a held source or a probe target, the hold stays.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import PurePosixPath
import re

RENDER_2D = frozenset("""
    atlas_inventory dirty_tracker gpu_capabilities graphite_image_provider
    headless_surface render_loop render_loop_android render_loop_apple
    render_loop_emscripten render_loop_state render_pass sdl3_surface
    skia_surface skia_surface_ganesh skp_capture texture_atlas
""".split())
GPU_PASS_STEMS = frozenset("""
    draco_decoder gpu_pass gpu_pass_internal gpu_readback gpu_readback_layout
    ktx2_decoder
""".split())
RENDERER3D_STEMS = frozenset({"renderer3d", "renderer3d_internal", "renderer3d_probe", "renderer3d_scene"})
RENDERER3D_LIBRARY = RENDERER3D_STEMS - {"renderer3d_probe"}
WGSL_STEMS = frozenset({"wgsl_compile", "wgsl_diagnostics"})
RENDER_HOLD = GPU_PASS_STEMS | RENDERER3D_STEMS | WGSL_STEMS
RENDERER3D_PROBES = frozenset({"pulp-renderer3d-probe", "pulp-scene3d-inspect-native"})
RENDER_HOLD_TARGETS = RENDERER3D_PROBES | {"pulp-wgsl-validate"}
VELLUM_RENDERER3D = "pulp-vellum-renderer3d"
LEGACY_RENDERER = frozenset({"pulp-render", "pulp::render", "Pulp::render"})
BUILT_SUFFIXES = frozenset({".c", ".cc", ".cpp", ".cxx", ".m", ".mm"})
LINK_COMMANDS = frozenset({"target_link_libraries", "pulp_add_test_suite", "pulp_add_test_group"})

Calls = dict[str, list[tuple[str, list[str]]]]
HELD_SOURCE = re.compile(
    r"(?<![\w.+-])(" + "|".join(sorted(RENDER_HOLD)) + r")\.(?:"
    + "|".join(suffix[1:] for suffix in sorted(BUILT_SUFFIXES)) + r")(?![\w.+-])")


def built_sources(parsed: Calls) -> set[tuple[bool, str]]:
    """(from core/render, stem) for every source file a CMake argument names."""
    found = set()
    for path, calls in parsed.items():
        for _, args in calls:
            for arg in args:
                for token in arg.split(";"):
                    source = PurePosixPath(token)
                    if source.suffix in BUILT_SUFFIXES:
                        in_render = path.startswith("core/render/") or "core/render/" in token
                        found.add((in_render, source.stem))
    return found


def target_links(parsed: Calls, target: str) -> set[str]:
    return {item for calls in parsed.values() for command, args in calls
            if command in LINK_COMMANDS and args and args[0] == target
            for arg in args[1:] for item in arg.split(";")}


@dataclass(frozen=True)
class RenderBoundary:
    deletion_stems: frozenset[str]
    held_stems: frozenset[str]
    held_targets: frozenset[str]
    ported_stems: frozenset[str]
    relocated_stems: frozenset[str]
    relocated_targets: frozenset[str]

    @classmethod
    def from_build(cls, parsed: Calls, unparsed: dict[str, str] | None = None) -> RenderBoundary:
        built = built_sources(parsed)
        # Fail closed: a held source named in an unparseable CMake file counts
        # as built from core/render, and a probe named there as not relocated.
        unreadable = (unparsed or {}).values()
        built |= {(True, match[1]) for text in unreadable for match in HELD_SOURCE.finditer(text)}
        probes_unreadable = any(probe in text for text in unreadable for probe in RENDERER3D_PROBES)

        def in_render(stems: frozenset[str]) -> bool:
            return any(inside and stem in stems for inside, stem in built)

        def outside_render(stems: frozenset[str]) -> bool:
            return any(not inside and stem in stems for inside, stem in built)

        ported = GPU_PASS_STEMS if not in_render(GPU_PASS_STEMS) else frozenset()
        wgsl_moved = not in_render(WGSL_STEMS) and outside_render(WGSL_STEMS)
        relocated = WGSL_STEMS if wgsl_moved else frozenset()
        targets = frozenset({"pulp-wgsl-validate"}) if wgsl_moved else frozenset()
        consumers_moved = not probes_unreadable and all(
            VELLUM_RENDERER3D in links and not links & LEGACY_RENDERER
            for links in (target_links(parsed, probe) for probe in RENDERER3D_PROBES))
        legacy_3d = (RENDERER3D_STEMS if ported and wgsl_moved and consumers_moved
                     and not in_render(RENDERER3D_LIBRARY) else frozenset())
        if legacy_3d:
            targets |= RENDERER3D_PROBES
        relocated |= legacy_3d
        return cls(RENDER_2D | ported | legacy_3d, RENDER_HOLD - ported - relocated,
                   RENDER_HOLD_TARGETS - targets, ported, relocated, targets)
