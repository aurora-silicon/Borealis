# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import hashlib
from pathlib import Path


def package_source_revision(root: Path | None = None) -> str:
    """Hash the Python source a long-lived daemon has loaded.

    Editable installs make code changes visible to new CLI processes while an
    existing daemon keeps its old modules in memory.  A content hash provides
    an exact, timestamp-independent reload boundary.
    """
    root = Path(root) if root is not None else Path(__file__).resolve().parent
    digest = hashlib.sha256()
    for path in sorted(root.glob("*.py"), key=lambda candidate: candidate.name):
        digest.update(path.name.encode("utf-8"))
        digest.update(b"\0")
        digest.update(path.read_bytes())
        digest.update(b"\0")
    return digest.hexdigest()
