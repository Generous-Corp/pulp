"""Source and platform checks for the static UI deletion inventory."""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath

from core_ui_ownership import STAYS, OwnershipError, ownership, repository_file, repository_path
from release_artifact_contents import ContentError, ProductMatrix
from release_build_matrix import MatrixLegError, vellum_ui_mode

MATRIX = "tools/scripts/release_product_matrix.json"
LOCK = "pulp.lock"
VIEW = "core/view"
LEGACY_BUILD = re.compile(
    r"-D\s*PULP_UI_FROM_VELLUM_IN_TREE(?::BOOL)?\s*=\s*[\"']?(?:OFF|FALSE|NO|0)\b", re.I
)


def platform_blockers(root: Path, paths: set[str], census: dict, host_root: str) -> dict:
    """Include indirect view users, paused release legs and explicit CI fallbacks."""
    edges = [row for key in ("14", "15")
             for row in census["units"][key]["remaining_references"]
             if (row["path"].startswith(host_root)
                 or row.get("command") in {"target_link_libraries", "target_sources"}
                 or "platform" in PurePosixPath(row["path"]).parts)]
    problems = []
    if edges:
        problems.append("platform UI edges remain")
    if census["unparsed_cmake"]:
        problems.append("unparsed CMake prevents checking platform UI edges")

    legacy = []
    if paths.intersection({MATRIX, LOCK, "CMakeLists.txt"}):
        try:
            matrix = ProductMatrix.load(repository_file(root, MATRIX, "release matrix", paths))
            lock = repository_file(root, LOCK, "SDK lock", paths)
            legacy = [platform for platform in matrix.platforms
                      if vellum_ui_mode(matrix, platform, lock) != "ON"]
        except (ContentError, MatrixLegError, OwnershipError, OSError, TypeError, ValueError) as error:
            problems.append(f"cannot determine release UI modes: {error}")
        if legacy:
            problems.append("release platforms still select the Pulp UI")

    workflows = []
    for path in sorted(paths):
        if path.startswith(".github/workflows/") and path.endswith((".yaml", ".yml")):
            try:
                source = repository_file(root, path, "workflow", paths).read_text(encoding="utf-8")
            except (OwnershipError, OSError, UnicodeError) as error:
                problems.append(f"cannot read workflow {path}: {error}")
                continue
            if any(LEGACY_BUILD.search(re.split(r"(?:^|\s)#", line, maxsplit=1)[0])
                   for line in source.splitlines()):
                workflows.append(path)
    if workflows:
        problems.append("workflows still request the Pulp UI")
    return {"platform_ui_edges": edges, "legacy_release_platforms": legacy,
            "legacy_workflows": workflows, "problems": problems}


@dataclass
class ViewPacket:
    """Resolve a proposed file or subtree before omitting any internal references."""

    prefix: str
    files: set[str] = field(default_factory=set)
    protected: list[str] = field(default_factory=list)
    spellings: set[str] = field(default_factory=set)
    problems: list[str] = field(default_factory=list)

    @classmethod
    def select(cls, root: Path, paths: set[str], prefix: str) -> ViewPacket:
        packet = cls(prefix)
        try:
            repository_path(root, prefix, "view removal")
            if prefix != VIEW and not prefix.startswith(VIEW + "/"):
                raise OwnershipError(f"expected a path under {VIEW}")
            packet.files = {path for path in paths if path == prefix or path.startswith(prefix + "/")}
            if not packet.files:
                raise OwnershipError(f"no tracked files under {prefix}")
            owners, problems = ownership(root)
            packet.problems.extend(problems)
            for path in sorted(packet.files):
                repository_file(root, path, "view removal", paths)
                if path not in owners or owners[path]["owner"] == STAYS:
                    packet.protected.append(path)
                name = PurePosixPath(path).name
                if name != "CMakeLists.txt":
                    packet.spellings.add(name)
                if "/include/" in path:
                    public = path.split("/include/", 1)[1]
                    packet.spellings.add(public)
                    packet.spellings.add(public.removeprefix("pulp/view/"))
        except (OwnershipError, OSError, ValueError, TypeError, KeyError) as error:
            packet.protected = sorted(packet.files)
            packet.problems.append(str(error))
        if packet.protected:
            packet.problems.append("packet contains Pulp-owned or unclassified files")
        return packet

    def references(self, path: str, reference: str) -> bool:
        if path in self.files:
            return False
        return (self.prefix == VIEW or reference == self.prefix
                or reference.startswith(self.prefix + "/") or reference in self.spellings)
