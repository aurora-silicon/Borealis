from __future__ import annotations

import ast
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


DEFAULT_PROFILE = "ans-gpu-wireless"
# `internal-storage` is the profile that boots Windows off the internal NVMe
# today. `internal-storage-usb4` is that same sealed shape plus the routed-USB4
# PIPE opt-in for the left port (mask 0x2); its direct-USB3 mask is unchanged at
# 0x4, so the right-port link carrying Ethernet and SSH is untouched. Both are
# explicit rather than derived: they are selected by name, never inferred from
# ans/wireless/xhc2 flags.
# The *-gpu-noacpi profiles are supervised recovery profiles: they keep Mu's
# GPU carveout/resource reservation path enabled, but compile-time suppress the
# NTAS0023 ACPI publication so Windows cannot start AppleAgxGpu. The
# internal-storage variant preserves the ANS/NVMe warm handoff and wireless
# policy of the normal internal-storage profile.
EXPLICIT_SAFE_PROFILES = {
    "internal-storage",
    "internal-storage-usb4",
    "gpu-noacpi",
    "internal-storage-gpu-noacpi",
}
COMMON_TOOL_DIRS = (
    Path("/opt/homebrew/bin"),
    Path("/opt/homebrew/sbin"),
    Path("/usr/local/bin"),
    Path("/usr/bin"),
    Path("/bin"),
)
SAFE_PROFILES = {
    (True, True, True): DEFAULT_PROFILE,
    (True, False, True): "ans-gpu",
    (False, True, True): "gpu-wireless",
    (False, False, True): "gpu",
    (True, True, False): "ans-gpu-wireless-no-xhc2",
    (True, False, False): "ans-gpu-no-xhc2",
    (False, True, False): "gpu-wireless-no-xhc2",
    (False, False, False): "gpu-no-xhc2",
}
SAFE_DUAL_USB3_PROFILES = {
    (True, True): "ans-gpu-wireless-usb3-dual",
    (True, False): "ans-gpu-usb3-dual",
    (False, True): "gpu-wireless-usb3-dual",
    (False, False): "gpu-usb3-dual",
}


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


class MuBuilder:
    def __init__(self, config: Config):
        self.config = config
        self.target = TargetSpec.load(config)

    def _profile_table(self) -> dict:
        manifest = self.target.mu_profile_manifest
        tree = ast.parse(manifest.read_text(encoding="utf-8"), filename=str(manifest))
        for node in tree.body:
            if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == "PROFILES" for t in node.targets):
                return ast.literal_eval(node.value)
        raise RuntimeError("Mu profile manifest has no literal PROFILES table")

    def profiles(self) -> list[str]:
        table = self._profile_table()
        if self.target.name != "j414s":
            profiles = sorted(
                profile
                for profile, policy in table.items()
                if policy.get("bootable")
                and all(policy.get(feature) for feature in self.target.required_features)
            )
            if not profiles:
                raise RuntimeError(
                    f"target {self.target.name!r} has no bootable Mu profiles"
                )
            return profiles
        profiles = sorted(
            set(SAFE_PROFILES.values())
            | set(SAFE_DUAL_USB3_PROFILES.values())
            | EXPLICIT_SAFE_PROFILES
        )
        missing = [profile for profile in profiles if profile not in table]
        if missing:
            raise RuntimeError(f"safe Mu profiles are missing: {', '.join(missing)}")
        if any(not table[profile].get("gpu") for profile in profiles):
            raise RuntimeError("a safe Mu profile disables the mandatory GPU")
        return profiles

    def profile_policy(self, profile: str) -> dict:
        """Return a copy of a validated target profile's declarative policy."""
        self.require_safe_profile(profile)
        return dict(self._profile_table()[profile])

    def resolve_profile(
        self, *, ans=True, wireless=True, xhc2=True, usb3_left=False,
        usb4_left=False,
    ) -> str:
        """Map the requested port decisions onto a sealed Mu profile.

        `usb4_left` is a real input, not padding to match a caller. A USB4
        tunnel on the left port is a different transport from direct USB3 on
        the left port: different PIPE mux value (0x11 vs 0x08), owned by the
        ACIO/NHI router in m1n1 rather than by Mu's deferred DWC3 switch. The
        `*-usb3-dual` profiles exist precisely so Mu performs that direct left
        switch, so a USB4-left run must never select one. There is no separate
        USB4 Mu profile because Mu has no USB4 role to enable.

        The mutual exclusion is the same rule `BootManager._environment`
        enforces on the launcher environment; it is repeated here because
        profile resolution happens first and would otherwise seal an artifact
        for a combination the launcher will reject.
        """
        if usb3_left and usb4_left:
            raise ValueError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY"
            )
        if self.target.name != "j414s":
            return self.require_safe_profile(self.target.default_profile)
        if xhc2 and usb3_left:
            profile = SAFE_DUAL_USB3_PROFILES[(bool(ans), bool(wireless))]
        else:
            profile = SAFE_PROFILES[(bool(ans), bool(wireless), bool(xhc2))]
        self.require_safe_profile(profile)
        return profile

    def require_safe_profile(self, profile: str) -> str:
        table = self._profile_table()
        if profile not in table:
            raise ValueError(f"unknown Mu profile {profile!r}")
        if self.target.name != "j414s":
            policy = table[profile]
            missing = sorted(
                feature
                for feature in self.target.required_features
                if not policy.get(feature)
            )
            if not policy.get("bootable") or missing:
                detail = f"; missing required features: {', '.join(missing)}" if missing else ""
                raise ValueError(
                    f"refusing unsafe Mu profile {profile!r} for {self.target.name}{detail}"
                )
            return profile
        safe = (
            set(SAFE_PROFILES.values())
            | set(SAFE_DUAL_USB3_PROFILES.values())
            | EXPLICIT_SAFE_PROFILES
        )
        internal_storage_profiles = {"internal-storage", "internal-storage-gpu-noacpi"}
        internal_storage_ready = profile not in internal_storage_profiles or all(
            table[profile].get(key)
            for key in ("gpu", "ans", "ans_acpi", "ans_dxe", "ans_block_io", "ans_preserve")
        )
        if profile not in safe or not table[profile].get("gpu") or not internal_storage_ready:
            raise ValueError(
                f"refusing unsafe Mu profile {profile!r}: GPU is mandatory; "
                "internal storage additionally requires ANS DXE, ACPI, Block I/O, and live handoff"
            )
        return profile

    @property
    def output_root(self) -> Path:
        return self.target.mu_output

    def _commit(self) -> str:
        return subprocess.check_output(
            ["git", "-C", str(self.config.mu), "rev-parse", "HEAD"], text=True
        ).strip()

    def artifact(self, profile: str) -> dict:
        commit = self._commit()
        output = self.output_root / profile / commit
        manifest_path = output / "artifacts" / "manifest.json"
        if not manifest_path.is_file():
            return {"ready": False, "profile": profile, "commit": commit, "path": str(output)}
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            source = manifest["source"]
            firmware_record = manifest["firmware"]
            firmware = output / firmware_record["path"]
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            valid = (
                manifest.get("schema") == self.target.mu_manifest_schema
                and manifest.get("artifact_status") == "READY_FOR_SUPERVISED_HARDWARE_TEST"
                and manifest.get("hardware_touched") is False
                and manifest.get("profile", {}).get("name") == profile
                and source.get("commit") == commit
                and firmware.is_file()
                and firmware.stat().st_size == firmware_record["size"]
                and digest == firmware_record["sha256"]
            )
        except (KeyError, OSError, ValueError, json.JSONDecodeError):
            valid = False
            source = {}
            firmware = output / "artifacts" / self.target.mu_firmware_name
            digest = None
        return {
            "ready": valid,
            "profile": profile,
            "commit": commit,
            "path": str(output / "artifacts"),
            "manifest": str(manifest_path),
            "firmware": str(firmware),
            "sha256": digest,
            "source_clean": source.get("clean") is True,
        }

    def _cache_path(self, profile: str, commit: str) -> Path:
        return self.output_root / profile / commit / ".auroradbg-source.json"

    def _cache_matches(self, profile: str, state: SourceState, artifact: dict) -> bool:
        if not artifact.get("ready"):
            return False
        if state.clean and artifact.get("source_clean"):
            return True
        try:
            cache = json.loads(
                self._cache_path(profile, artifact["commit"]).read_text(encoding="utf-8")
            )
        except (OSError, ValueError, json.JSONDecodeError):
            return False
        return cache.get("fingerprint") == state.fingerprint

    def ensure(
        self,
        profile: str,
        *,
        force=False,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        state = git_source_state(self.config.mu)
        artifact = self.artifact(profile)
        if not force and self._cache_matches(profile, state, artifact):
            return {
                "reused": True,
                "artifact": artifact,
                "source": {
                    "fingerprint": state.fingerprint,
                    "clean": state.clean,
                    "changes": state.changes,
                },
            }
        built = self.build(profile, progress=progress)
        artifact = self.artifact(profile)
        if not artifact["ready"]:
            raise RuntimeError("native Mu build completed without a valid sealed artifact")
        state = git_source_state(self.config.mu)
        cache_path = self._cache_path(profile, artifact["commit"])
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
        profile: str | None = None,
        *,
        ans=True,
        wireless=True,
        xhc2=True,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        profile = self.require_safe_profile(profile) if profile else self.resolve_profile(ans=ans, wireless=wireless, xhc2=xhc2)
        doctor = self.doctor()
        if not doctor["ready"]:
            raise RuntimeError(
                "native Mu build prerequisites are incomplete: "
                + ", ".join(doctor["missing_tools"] + doctor["uninitialized_submodules"])
            )
        script = self.target.mu_build_script
        env = os.environ.copy()
        env["AURORADBG_MU_OUTPUT_ROOT"] = str(self.output_root)
        process = subprocess.Popen(
            [str(script), profile], cwd=self.config.mu, env=env,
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
        return {"profile": profile, "output": combined, "stderr": ""}
