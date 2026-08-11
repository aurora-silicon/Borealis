from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from .config import Config


@dataclass(frozen=True, slots=True)
class AcceptanceCandidate:
    profile: str
    mu_artifacts: Path
    firmware_sha256: str


@dataclass(frozen=True, slots=True)
class TargetSpec:
    name: str
    description: str
    boot_runner: Path
    mu_profile_manifest: Path
    mu_build_script: Path
    mu_output: Path
    m1n1_output: Path
    m1n1_source: Path
    m1n1_builder: Path
    m1n1_manifest_schema: str
    mu_manifest_schema: str
    mu_firmware_name: str
    default_profile: str
    default_usb3_right: bool
    required_features: frozenset[str]
    left_usb3_acceptance: AcceptanceCandidate | None
    #
    # Whether this target reaches its m1n1 by RAM-chainloading the sealed
    # artifact, or by running the image already installed on the machine.
    #
    # J813 must not chainload.  The handover destroys cpu0: it reads cold in
    # the resident image immediately before the chainload and is already in the
    # unrecoverable 0x10 state at the first instruction of the chainloaded
    # image, with the PMGR start bank untouched.  Every "nine cores on M5"
    # result was this, not a property of the machine.  Now that the MADT
    # enables E-core 0, a failed CPU_ON for MPIDR 0 is not degraded gracefully
    # either -- Windows answers with PSCI SYSTEM_RESET -- so a chainloaded boot
    # ends the machine rather than quietly losing a core.
    #
    # Only launch-uefi.sh implements --no-chainload; launch-windows.sh (j414s)
    # does not, which is why this is per-target rather than global.
    #
    chainload: bool = True

    @classmethod
    def load(cls, config: "Config") -> "TargetSpec":
        manifest = config.drivers / "targets" / config.target / "target.json"
        raw = json.loads(manifest.read_text(encoding="utf-8"))
        if raw.get("schema") != "aurora.target.v1" or raw.get("name") != config.target:
            raise RuntimeError(f"invalid Aurora target manifest: {manifest}")

        def relative(root: Path, key: str) -> Path:
            value = Path(raw[key])
            if value.is_absolute() or ".." in value.parts:
                raise RuntimeError(f"target manifest {key} must be a safe relative path")
            return root / value

        acceptance = raw.get("acceptance_candidates", {}).get("left_usb3_only")
        left_usb3_acceptance = None
        if acceptance is not None:
            if set(acceptance) != {"profile", "mu_artifacts", "firmware_sha256"}:
                raise RuntimeError("left_usb3_only acceptance candidate has invalid fields")
            value = Path(acceptance["mu_artifacts"])
            digest = acceptance["firmware_sha256"]
            if value.is_absolute() or ".." in value.parts:
                raise RuntimeError("left_usb3_only mu_artifacts must be a safe relative path")
            if not isinstance(digest, str) or len(digest) != 64 or any(
                character not in "0123456789abcdef" for character in digest
            ):
                raise RuntimeError("left_usb3_only firmware_sha256 is invalid")
            left_usb3_acceptance = AcceptanceCandidate(
                profile=acceptance["profile"],
                mu_artifacts=config.drivers / value,
                firmware_sha256=digest,
            )

        m1n1_repo = raw.get("m1n1_repo")
        m1n1_source = (
            config.m1n1
            if m1n1_repo is None
            else relative(config.workspace, "m1n1_repo")
        )

        builder_value = Path(
            raw.get("m1n1_builder", "tools/build-j414s-windows-unified.py")
        )
        if builder_value.is_absolute() or ".." in builder_value.parts:
            raise RuntimeError("target manifest m1n1_builder must be a safe relative path")

        return cls(
            name=raw["name"],
            description=raw["description"],
            boot_runner=relative(config.drivers, "boot_runner"),
            mu_profile_manifest=relative(config.mu, "mu_profile_manifest"),
            mu_build_script=relative(config.mu, "mu_build_script"),
            mu_output=relative(config.drivers, "mu_output"),
            m1n1_output=relative(config.drivers, "m1n1_output"),
            m1n1_source=m1n1_source,
            m1n1_builder=m1n1_source / builder_value,
            m1n1_manifest_schema=raw.get(
                "m1n1_manifest_schema", "ntasi.j414s.m1n1-unified.v1"
            ),
            mu_manifest_schema=raw.get(
                "mu_manifest_schema", "ntasi.j414s.mu-profile.v2"
            ),
            mu_firmware_name=raw.get(
                "mu_firmware_name", "MACBOOKPROEARLY2023_EFI.fd"
            ),
            default_profile=raw["default_profile"],
            default_usb3_right=bool(raw.get("default_usb3_right", True)),
            required_features=frozenset(raw.get("required_features", ())),
            left_usb3_acceptance=left_usb3_acceptance,
            chainload=bool(raw.get("chainload", True)),
        )
