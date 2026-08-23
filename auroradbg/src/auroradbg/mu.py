# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import ast
import importlib.util
import hashlib
import json
import os
import platform
import shutil
import subprocess
from pathlib import Path
from typing import Callable

from .config import Config
from .source_state import SourceState, git_source_state
from .target import TargetSpec


#
# The boot flags map straight onto mu's feature set. There is no configuration name in
# between: `--no-wireless` turns off the `wireless` feature and nothing else.
#
# GPU is mandatory. A firmware that does not reserve the GPU carveout reaches
# no desktop, and it used to be enforced by refusing configuration names; it is now a
# check on the resolved feature set, which cannot be routed around by adding a
# name.
#
COMMON_TOOL_DIRS = (
    Path("/opt/homebrew/bin"),
    Path("/opt/homebrew/sbin"),
    Path("/usr/local/bin"),
    Path("/usr/bin"),
    Path("/bin"),
)


def _find_tool(name: str, *preferred: Path) -> Path | None:
    """Find build tools even when launchd supplies its minimal default PATH."""
    for candidate in preferred:
        if candidate.is_file():
            return candidate
    if found := shutil.which(name):
        return Path(found)
    for directory in COMMON_TOOL_DIRS:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    return None


MANDATORY = ("gpu",)

# Booting off the internal NVMe needs the whole ANS chain, not just `ans`.
STORAGE_CHAIN = ("ans", "ans-acpi", "ans-dxe", "ans-block-io", "ans-preserve")


class MuFeatureError(ValueError):
    pass


class MuBuilder:
    def __init__(self, config: Config):
        self.config = config
        self.target = TargetSpec.load(config)

    def _features(self):
        """mu's Platform/Features.py, imported from the checkout."""
        module_path = self.config.mu / "Platform" / "Features.py"
        if not module_path.is_file():
            raise RuntimeError(
                f"mu checkout has no {module_path.relative_to(self.config.mu)}")
        spec = importlib.util.spec_from_file_location("aurora_mu_features", module_path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def toggles(self, *, ans=True, wireless=True, xhc2=True, usb3_left=False,
                usb4_left=False) -> tuple[list[str], list[str]]:
        """Turn the requested port decisions into --with / --without lists.

        usb4_left is a real input, not padding. A USB4 tunnel on the left port
        is a different transport from direct USB3 on the left port: a different
        PIPE mux value, owned by the ACIO/NHI router in m1n1 rather than by
        Mu's deferred DWC3 switch. Mu has no USB4 role to enable, so a USB4-left
        run must not ask for the direct left switch.

        The mutual exclusion is the same rule BootManager._environment enforces
        on the launcher environment; it is repeated because this runs first and
        would otherwise build an image for a combination the launcher rejects.
        """
        if usb3_left and usb4_left:
            raise MuFeatureError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY")
        without = []
        if not ans:
            without.extend(STORAGE_CHAIN)
        if not wireless:
            without.append("wireless")
        if not xhc2 or usb3_left:
            without.append("xhc2")
        return [], without

    def configuration(self, **kwargs) -> str:
        features = self._features()
        with_, without = self.toggles(**kwargs)
        device = self.target.name
        on = features.resolve(device, with_, without)
        missing = [name for name in MANDATORY if name not in on]
        if missing:
            raise MuFeatureError(
                f"refusing a build without {', '.join(missing)}: GPU is mandatory")
        if any(name in on for name in STORAGE_CHAIN) and not all(
                name in on for name in STORAGE_CHAIN):
            raise MuFeatureError(
                "internal storage needs the whole ANS chain: "
                + ", ".join(STORAGE_CHAIN))
        return features.slug(device, with_, without)

    @property
    def output_root(self) -> Path:
        return self.target.mu_output

    def _commit(self) -> str:
        return subprocess.check_output(
            ["git", "-C", str(self.config.mu), "rev-parse", "HEAD"], text=True
        ).strip()

    def artifact(self, configuration: str) -> dict:
        commit = self._commit()
        output = self.output_root / configuration / commit
        manifest_path = output / "artifacts" / "manifest.json"
        if not manifest_path.is_file():
            return {"ready": False, "configuration": configuration, "commit": commit, "path": str(output)}
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            source = manifest["source"]
            firmware_record = manifest["firmware"]
            firmware = output / "artifacts" / firmware_record["name"]
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            valid = (
                manifest.get("schema") == "aurora.mu-firmware.v1"
                and manifest.get("device") == self.target.name
                and manifest.get("configuration") == configuration
                and source.get("commit") == commit
                and firmware.is_file()
                and firmware.stat().st_size == firmware_record["size"]
                and digest == firmware_record["sha256"]
            )
        except (KeyError, OSError, ValueError, json.JSONDecodeError):
            valid = False
            source = {}
            firmware = output / "artifacts"
            digest = None
        return {
            "ready": valid,
            "configuration": configuration,
            "commit": commit,
            "path": str(output / "artifacts"),
            "manifest": str(manifest_path),
            "firmware": str(firmware),
            "sha256": digest,
            "source_clean": source.get("clean") is True,
        }

    def _cache_path(self, configuration: str, commit: str) -> Path:
        return self.output_root / configuration / commit / ".auroradbg-source.json"

    def _cache_matches(self, configuration: str, state: SourceState, artifact: dict) -> bool:
        if not artifact.get("ready"):
            return False
        if state.clean and artifact.get("source_clean"):
            return True
        try:
            cache = json.loads(
                self._cache_path(configuration, artifact["commit"]).read_text(encoding="utf-8")
            )
        except (OSError, ValueError, json.JSONDecodeError):
            return False
        return cache.get("fingerprint") == state.fingerprint

    def ensure(
        self,
        configuration: str,
        *,
        force=False,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        state = git_source_state(self.config.mu)
        artifact = self.artifact(configuration)
        if not force and self._cache_matches(configuration, state, artifact):
            return {
                "reused": True,
                "artifact": artifact,
                "source": {
                    "fingerprint": state.fingerprint,
                    "clean": state.clean,
                    "changes": state.changes,
                },
            }
        built = self.build(configuration, progress=progress)
        artifact = self.artifact(configuration)
        if not artifact["ready"]:
            raise RuntimeError("native Mu build completed without a valid sealed artifact")
        state = git_source_state(self.config.mu)
        cache_path = self._cache_path(configuration, artifact["commit"])
        cache_path.write_text(
            json.dumps({"fingerprint": state.fingerprint, "clean": state.clean}) + "\n",
            encoding="utf-8",
        )
        return {
            "reused": False,
            "artifact": artifact,
            "source": {
                "fingerprint": state.fingerprint,
                "clean": state.clean,
                "changes": state.changes,
            },
            "build": built,
        }

    def doctor(self) -> dict:
        llvm_bin = Path(os.environ.get("AURORADBG_LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
        configured_python = os.environ.get("AURORADBG_MU_PYTHON")
        native_python = (
            Path(configured_python)
            if configured_python
            else _find_tool("python3.12", Path("/opt/homebrew/bin/python3.12"))
            or _find_tool("python3")
        )
        fixed = {
            "clang": llvm_bin / "clang",
            "llvm-lib": llvm_bin / "llvm-lib",
            "llvm-rc": llvm_bin / "llvm-rc",
        }
        candidates = {
            **fixed,
            "lld-link": _find_tool("lld-link", llvm_bin / "lld-link"),
            **{name: _find_tool(name) for name in ("make", "iasl", "nasm")},
            "python": native_python,
        }
        tool_state = {
            name: {"path": str(path) if path else None, "present": path is not None and path.is_file()}
            for name, path in candidates.items()
        }
        submodules = []
        completed = subprocess.run(
            ["git", "-C", str(self.config.mu), "submodule", "status", "--recursive"],
            check=False, capture_output=True, text=True,
        )
        for line in completed.stdout.splitlines():
            submodules.append({"line": line, "initialized": not line.startswith("-")})
        missing = [name for name, state in tool_state.items() if not state["present"]]
        uninitialized = [item["line"] for item in submodules if not item["initialized"]]
        return {
            "supported_host": platform.system() == "Darwin" and platform.machine() == "arm64",
            "host": {"system": platform.system(), "machine": platform.machine()},
            "tools": tool_state,
            "submodules": submodules,
            "venv": str(self.config.mu / ".venv-native"),
            "ready": not missing and not uninitialized and platform.system() == "Darwin" and platform.machine() == "arm64",
            "missing_tools": missing,
            "uninitialized_submodules": uninitialized,
            "notes": [
                "CLANGPDB requires Homebrew LLVM's clang, llvm-lib, and llvm-rc plus lld-link; the native frontend assembles them into an output-local prefix.",
                "A native build keeps Build/ and Conf/ outside the source identity recorded in the manifest.",
                "abg always builds Mu natively on Apple Silicon and applies the full PE/COFF and manifest validation.",
            ],
        }

    def build(
        self,
        configuration: str | None = None,
        *,
        ans=True,
        wireless=True,
        xhc2=True,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        if configuration is None:
            configuration = self.configuration(ans=ans, wireless=wireless, xhc2=xhc2)
        doctor = self.doctor()
        if not doctor["ready"]:
            raise RuntimeError(
                "native Mu build prerequisites are incomplete: "
                + ", ".join(doctor["missing_tools"] + doctor["uninitialized_submodules"])
            )
        env = os.environ.copy()
        env["AURORADBG_MU_OUTPUT_ROOT"] = str(self.output_root)
        # Tools/mu-build takes the device and the toggles, not a name. Rebuild
        # them from the same flags so what runs matches what was resolved.
        with_, without = self.toggles(ans=ans, wireless=wireless, xhc2=xhc2)
        command = [str(self.config.mu / "Tools" / "mu-build"), self.target.name]
        for name in with_:
            command += ["--with", name]
        for name in without:
            command += ["--without", name]
        process = subprocess.Popen(
            command, cwd=self.config.mu, env=env,
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=1,
        )
        output = []
        assert process.stdout is not None
        for line in process.stdout:
            output.append(line)
            if progress and (message := line.rstrip()):
                progress(message)
        returncode = process.wait()
        combined = "".join(output)
        if returncode:
            raise RuntimeError(combined)
        return {"configuration": configuration, "output": combined, "stderr": ""}
