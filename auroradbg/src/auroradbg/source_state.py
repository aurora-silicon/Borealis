# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import hashlib
import os
import subprocess
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True, slots=True)
class SourceState:
    fingerprint: str
    clean: bool
    changes: int


def _git(root: Path, *args: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(root), *args])


def git_source_state(root: Path) -> SourceState:
    """Hash committed, modified, staged, untracked, and submodule source state."""
    root = root.resolve()
    submodules = _git(root, "submodule", "status", "--recursive").decode(
        "utf-8", "surrogateescape"
    )
    repositories = [root]
    for line in submodules.splitlines():
        fields = line.lstrip("-+U ").split()
        if len(fields) >= 2:
            candidate = root / fields[1]
            if candidate.is_dir():
                repositories.append(candidate)

    digest = hashlib.sha256()
    changes = 0
    for repository in repositories:
        relative = os.path.relpath(repository, root).encode("utf-8", "surrogateescape")
        digest.update(b"repo\0" + relative + b"\0")
        digest.update(_git(repository, "rev-parse", "HEAD").strip() + b"\0")
        status = _git(
            repository,
            "status",
            "--porcelain=v1",
            "-z",
            "--untracked-files=all",
            "--ignore-submodules=none",
        )
        changes += status.count(b"\0")
        digest.update(b"status\0" + status)
        digest.update(b"diff\0" + _git(repository, "diff", "--binary", "HEAD"))
        digest.update(b"cached\0" + _git(repository, "diff", "--cached", "--binary", "HEAD"))
        untracked = _git(repository, "ls-files", "--others", "--exclude-standard", "-z")
        for raw_name in filter(None, untracked.split(b"\0")):
            name = raw_name.decode("utf-8", "surrogateescape")
            path = repository / name
            digest.update(b"untracked\0" + raw_name + b"\0")
            if path.is_symlink():
                digest.update(b"link\0" + os.readlink(path).encode("utf-8", "surrogateescape"))
            elif path.is_file():
                with path.open("rb") as stream:
                    for block in iter(lambda: stream.read(1024 * 1024), b""):
                        digest.update(block)
            digest.update(b"\0")
    digest.update(b"submodules\0" + submodules.encode("utf-8", "surrogateescape"))
    return SourceState(digest.hexdigest(), changes == 0, changes)
