# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import hashlib
import json
import os
import subprocess
from pathlib import Path

from .config import Config
from .source_state import git_source_state
from .target import TargetSpec


M1N1_MANIFEST_SCHEMA = "ntasi.m1n1-unified.v2"
M1N1_BUILDER = "tools/build.py"


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


class M1N1Builder:
    """Build and verify the exact Aurora m1n1 commit used by a boot."""

    def __init__(self, config: Config):
        self.config = config
        self.target = TargetSpec.load(config)

    @property
    def output_root(self) -> Path:
        return self.target.m1n1_output

    def _git(self, *args: str) -> str:
        return subprocess.check_output(
            ["git", "-C", str(self.config.m1n1), *args], text=True
        ).strip()

    def doctor(self) -> dict:
        branch = self._git("branch", "--show-current")
        commit = self._git("rev-parse", "HEAD")
        dirty = bool(self._git("status", "--porcelain", "--untracked-files=no"))
        completed = subprocess.run(
            ["git", "-C", str(self.config.m1n1), "submodule", "status", "--recursive"],
            check=False,
            capture_output=True,
            text=True,
        )
        submodules = [
            {"line": line, "initialized": not line.startswith("-")}
            for line in completed.stdout.splitlines()
        ]
        builder = self.config.m1n1 / M1N1_BUILDER
        return {
            "branch": branch,
            "commit": commit,
            "clean": not dirty,
            "builder": str(builder),
            "builder_present": builder.is_file(),
            "submodules": submodules,
            "ready": (
                not dirty
                and builder.is_file()
                and completed.returncode == 0
                and all(item["initialized"] for item in submodules)
            ),
        }

    def artifact(self, source=None) -> dict:
        commit = self._git("rev-parse", "HEAD")
        source = source or git_source_state(self.config.m1n1)
        artifacts = self.output_root / commit / source.fingerprint / "artifacts"
        manifest_path = artifacts / "manifest.json"
        if not manifest_path.is_file():
            return {"ready": False, "commit": commit, "path": str(artifacts)}
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        if (
            manifest.get("schema") != M1N1_MANIFEST_SCHEMA
            or manifest.get("target") != self.target.name
        ):
            raise RuntimeError(f"unexpected m1n1 manifest schema: {manifest_path}")
        if manifest.get("source", {}).get("commit") != commit:
            raise RuntimeError(f"m1n1 manifest does not describe current HEAD: {manifest_path}")
        if manifest.get("source", {}).get("fingerprint") != source.fingerprint:
            raise RuntimeError(f"m1n1 manifest does not describe current source: {manifest_path}")
        files = {}
        for name, sealed in manifest.get("files", {}).items():
            path = artifacts / name
            if not path.is_file():
                raise RuntimeError(f"m1n1 artifact is missing: {path}")
            actual = _sha256(path)
            if actual != sealed.get("sha256"):
                raise RuntimeError(f"m1n1 artifact hash mismatch: {path}")
            files[name] = {"path": str(path), "size": path.stat().st_size, "sha256": actual}
        required = {"m1n1.macho", "m1n1.elf", "m1n1.bin"}
        if set(files) != required:
            raise RuntimeError(f"m1n1 manifest file set is incomplete: {manifest_path}")
        return {
            "ready": True,
            "commit": commit,
            "branch": manifest["source"]["branch"],
            "source": manifest["source"],
            "path": str(artifacts),
            "manifest": str(manifest_path),
            "manifest_sha256": _sha256(manifest_path),
            "files": files,
        }

    def build(self, *, jobs: int | None = None, initialize=True, validate_only=False) -> dict:
        """Run m1n1's own builder and verify what it sealed.

        Each repo owns its build infrastructure. auroradbg composes them, so
        the only thing here is invoking tools/build.py and checking the
        artifact it produced against the source it was produced from.
        """
        builder = self.config.m1n1 / M1N1_BUILDER
        if not builder.is_file():
            raise FileNotFoundError(f"m1n1 builder not found: {builder}")
        if initialize and not validate_only:
            initialized = subprocess.run(
                ["git", "-C", str(self.config.m1n1), "submodule", "update", "--init", "--recursive"],
                check=False, capture_output=True, text=True,
            )
            if initialized.returncode:
                raise RuntimeError(initialized.stdout + initialized.stderr)

        command = [
            str(self.config.python), str(builder),
            "--target", self.target.name,
            "--output", str(self.output_root),
        ]
        if jobs is not None:
            command.extend(("--jobs", str(jobs)))
        if validate_only:
            command.append("--validate-only")

        source = git_source_state(self.config.m1n1)
        env = os.environ.copy()
        env["AURORADBG_SOURCE_FINGERPRINT"] = source.fingerprint
        completed = subprocess.run(
            command, cwd=self.config.m1n1, env=env,
            check=False, capture_output=True, text=True,
        )
        if completed.returncode:
            raise RuntimeError(completed.stdout + completed.stderr)
        if validate_only:
            return {"valid": True, "output": completed.stdout, "stderr": completed.stderr}
        return {
            "reused": False,
            "output": completed.stdout,
            "stderr": completed.stderr,
            "artifact": self.artifact(source),
        }

    def ensure(
        self, *, jobs: int | None = None, force=False, initialize=True,
    ) -> dict:
        source = git_source_state(self.config.m1n1)
        existing = self.artifact(source)
        sealed = existing.get("source", {})
        source_matches = (
            source.clean and sealed.get("clean", True)
        ) or sealed.get("fingerprint") == source.fingerprint
        if not force and existing["ready"] and source_matches:
            return {"reused": True, "artifact": existing}
        return self.build(jobs=jobs, initialize=initialize)
