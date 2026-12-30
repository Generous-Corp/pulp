"""Source and platform checks for the static UI deletion inventory."""

from __future__ import annotations

import hashlib
import re
from dataclasses import dataclass, field
from pathlib import Path, PurePosixPath

from core_ui_ownership import (
    STAYS, OwnershipError, ownership, read_export_pin, repository_file, repository_path,
)
from release_artifact_contents import ContentError, ProductMatrix
from release_build_matrix import MatrixLegError, vellum_ui_mode

MATRIX = "tools/scripts/release_product_matrix.json"
LOCK = "pulp.lock"
VIEW = "core/view"
UI_MODE = re.compile(
    r"-D\s*PULP_UI_FROM_VELLUM_IN_TREE\b(?::\w+)?(?:\s*=\s*([^\s;)]*))?", re.I
)
WORKFLOW_COMMENT = re.compile(r"""("(?:\\.|[^"\\])*"|'(?:''|[^'])*'|\\.)|(?<!\S)#.*""")


def workflow_modes(source: str) -> set[str]:
    """Retain quoted hashes. A flag without a literal assignment is unresolved."""
    modes = set()
    for line in re.sub(r"[\\\x60]\r?\n", "", source).splitlines():
        command = WORKFLOW_COMMENT.sub(lambda m: m[1] or "", line)
        command = command.replace('"', "").replace("'", "")
        modes.update(value.upper() for value in UI_MODE.findall(command))
    return modes


def verified_exports(root: Path, paths: set[str]) -> tuple[list[str], list[str]]:
    pin, _, exported = read_export_pin(root, paths)
    receipt = repository_file(root, pin["receipt_path"], "export receipt", paths)
    if hashlib.sha256(receipt.read_bytes()).hexdigest() != pin.get("receipt_sha256"):
        raise OwnershipError("export receipt digest missing or does not match pin")
    return pin["frozen_paths"], exported


def platform_blockers(root: Path, paths: set[str], census: dict) -> dict:
    """Include indirect view users, paused release legs and explicit CI fallbacks."""
    edges = census["platform_ui_edges"]
    problems = list(census["ownership_problems"])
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
    unresolved = []
    for path in sorted(paths):
        if path.startswith(".github/workflows/") and path.endswith((".yaml", ".yml")):
            try:
                source = repository_file(root, path, "workflow", paths).read_text(encoding="utf-8")
            except (OwnershipError, OSError, UnicodeError) as error:
                problems.append(f"cannot read workflow {path}: {error}")
                continue
            # A shell or matrix value cannot prove the UI mode of every job.
            values = workflow_modes(source)
            off = {"OFF", "FALSE", "NO", "0"}
            if values & off:
                workflows.append(path)
            if values - off - {"ON", "TRUE", "YES", "1"}:
                unresolved.append(path)
    if workflows:
        problems.append("workflows still request the Pulp UI")
    if unresolved:
        problems.append("workflow UI modes are unresolved")
    return {"platform_ui_edges": edges, "legacy_release_platforms": legacy,
            "legacy_workflows": workflows, "unresolved_workflows": unresolved, "problems": problems}


@dataclass
class ViewPacket:
    """Resolve a proposed file or subtree before omitting any internal references."""

    prefix: str
    files: set[str] = field(default_factory=set)
    protected: list[str] = field(default_factory=list)
    spellings: set[str] = field(default_factory=set)
    ambiguous: set[str] = field(default_factory=set)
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
            verified_exports(root, paths)
            owners, problems = ownership(root)
            packet.problems.extend(problems)
            for path in sorted(packet.files):
                repository_file(root, path, "view removal", paths)
                if path not in owners or owners[path]["owner"] == STAYS:
                    packet.protected.append(path)
                # A private include root can start at any parent of the header.
                parts = PurePosixPath(path).parts
                for index in range(1, len(parts)):
                    spelling = "/".join(parts[index:])
                    if spelling != "CMakeLists.txt":
                        packet.spellings.add(spelling)
            # Private include roots are not known without a configured build.
            # A suffix alone cannot identify a packet file if another tree shares it.
            for path in paths - packet.files:
                parts = path.split("/")
                for index in range(len(parts)):
                    spelling = "/".join(parts[index:])
                    if spelling in packet.spellings:
                        packet.ambiguous.add(spelling)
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
