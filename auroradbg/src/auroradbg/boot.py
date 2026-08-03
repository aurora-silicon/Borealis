from __future__ import annotations

import hashlib
import json
import os
import pty
import re
import signal
import subprocess
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

from .config import Config
from .errors import BusyError
from .hv_client import HVClient
from .m1n1 import M1N1Manager
from .processes import external_proxy_owners
from .target import TargetSpec


OUTCOMES = (
    # The debug module prints help that names win_bugcheck() and
    # KiBugCheckData during every healthy boot. Only its explicit stop banner
    # or decoded active record is a bugcheck outcome.
    ("bugcheck", ("=== WIN BUGCHECK ===", "WIN bugcheck active=")),
    ("guest-exception", ("Guest exception",)),
    ("hv-panic", ("HV panic", "Entering panic shell")),
    ("windows", ("AGENT READY",)),
)


def _psci_reset_request(text: str) -> str | None:
    """Return the exact PSCI lifecycle request only with positive evidence."""
    if "PSCI SYSTEM HOLD" not in text:
        return None
    if "requested SYSTEM_OFF" in text or "PSCI request 0x84000008" in text:
        return "SYSTEM_OFF"
    if "requested SYSTEM_RESET" in text or any(
        marker in text for marker in (
            "PSCI request 0x84000009",  # SYSTEM_RESET
            "PSCI request 0x84000012",  # SYSTEM_RESET2
        )
    ):
        return "SYSTEM_RESET"
    return None

MILESTONES = (
    ("m1n1", ("[1/3] Rebooting target",), "m1n1 preparing and chainloading"),
    ("mu", ("[3/3] Launching Mu firmware",), "Mu firmware launched"),
    ("windows", ("Mu ExitBootServices observed",), "Windows booting"),
)


@dataclass(slots=True)
class BootRun:
    profile: str
    pid: int
    started_at: float
    log: Path
    state: str = "launching"
    outcome: str | None = None
    returncode: int | None = None
    detail: dict | None = None
    milestones: set[str] = field(default_factory=set)


class BootManager:
    """Keep the launcher's PTY alive and classify every terminal boot outcome."""
    def __init__(self, config: Config, m1n1: M1N1Manager, hv: HVClient, *, events=None, on_outcome=None):
        self.config, self.m1n1, self.hv = config, m1n1, hv
        self.target = TargetSpec.load(config)
        self.events = events
        self.on_outcome = on_outcome
        self.run: BootRun | None = None
        self._process: subprocess.Popen | None = None
        self._lock = threading.Lock()
        self._changed = threading.Condition(self._lock)

    def list_profiles(self) -> dict:
        root = self.target.mu_output
        profiles = {}
        if root.exists():
            for profile in root.iterdir():
                candidates = sorted(profile.glob("*/artifacts"), key=lambda p: p.stat().st_mtime, reverse=True)
                if candidates:
                    profiles[profile.name] = str(candidates[0])
        return profiles

    def _artifact_paths(
        self,
        profile: str,
        m1n1_artifacts: Path | None,
        mu_artifacts: Path | None,
    ) -> tuple[Path, Path]:
        if m1n1_artifacts is None:
            candidates = sorted(
                self.target.m1n1_output.glob("*/artifacts"),
                key=lambda path: path.stat().st_mtime,
                reverse=True,
            )
            if not candidates:
                raise FileNotFoundError("no built m1n1 artifact; run `abg boot prepare`")
            m1n1_artifacts = candidates[0]
        if mu_artifacts is None:
            candidates = sorted(
                (self.target.mu_output / profile).glob("*/artifacts"),
                key=lambda path: path.stat().st_mtime,
                reverse=True,
            )
            if not candidates:
                raise FileNotFoundError(
                    f"no built Mu artifact for {profile!r}; run `abg boot prepare`"
                )
            mu_artifacts = candidates[0]
        return Path(m1n1_artifacts), Path(mu_artifacts)

    def _pin_left_usb3_artifact(
        self, profile: str, mu_artifacts: Path | None, *,
        usb3_right: bool | None, usb3_left: bool, usb4_left: bool = False,
    ) -> Path | None:
        """Select the sealed first-acceptance FD for the exact left-only run.

        `usb4_left` is accepted because both call sites forward it, and it
        MATTERS rather than being decorative: the sealed FD pinned here is the
        left-port direct-USB3 acceptance artifact, so a USB4-left run must not
        receive it. The two are already mutually exclusive at the launcher
        (see the usb3_left/usb4_left check in `_command`), and the guard below
        keeps this selection consistent with that.
        """
        candidate = self.target.left_usb3_acceptance
        effective_right = (
            not profile.endswith("-no-xhc2")
            if usb3_right is None else usb3_right
        )
        if profile.endswith("-no-xhc2"):
            effective_right = False
        if (
            candidate is not None
            and profile == candidate.profile
            and usb3_left
            and not usb4_left
            and not effective_right
        ):
            return Path(mu_artifacts) if mu_artifacts is not None else candidate.mu_artifacts
        return mu_artifacts

    def _winpe_errors(
        self,
        winpe_image: Path | None,
        winpe_image_sha256: str | None,
    ) -> list[str]:
        """Fail closed on any requested RAM disk that would not actually boot.

        A boot payload must never be silently dropped. Historically the WinPE
        image was passed only through `AURORA_WINPE_IMAGE` in the *client's*
        environment, which the daemon never sees, so `boot validate` reported
        PASS while the launcher appended no RAM disk at all and Mu fell through
        to the internal ESP. Both halves are now explicit argv, and anything
        incomplete or mismatched is a hard error rather than a silent drop.
        """
        if winpe_image is None and winpe_image_sha256 is None:
            return []
        errors = []
        if winpe_image is None or winpe_image_sha256 is None:
            return [
                "WinPE RAM disk requires both --winpe-image and "
                "--winpe-image-sha256; refusing to boot with a partial pin"
            ]
        image = Path(winpe_image)
        if not image.is_file():
            errors.append(f"WinPE RAM disk image is missing: {image}")
        if not re.fullmatch(r"[0-9a-f]{64}", winpe_image_sha256 or ""):
            errors.append(
                "WinPE RAM disk --winpe-image-sha256 must be 64 lowercase hex "
                f"characters, got {winpe_image_sha256!r}"
            )
        if errors:
            return errors
        digest = hashlib.sha256(image.read_bytes()).hexdigest()
        if digest != winpe_image_sha256:
            errors.append(
                f"WinPE RAM disk SHA-256 mismatch for {image}: expected "
                f"{winpe_image_sha256}, measured {digest}"
            )
            return errors
        # A correct-but-unbootable image is just as wasteful as a missing one.
        # Mu's BootRamdiskHelperDxe only sets BootNext once it finds the exact
        # VirtualDisk/HD(1,GPT) data child, and EDK2's PartitionDxe only
        # publishes that child for a GPT-partitioned disk. A bare FAT volume
        # registers as a RAM disk and then dead-ends in ConnectController with
        # EFI_NOT_FOUND, so the firmware silently boots the internal ESP
        # instead. Require the GPT signature at LBA1 up front.
        with image.open("rb") as stream:
            stream.seek(512)
            gpt_signature = stream.read(8)
        if gpt_signature != b"EFI PART":
            errors.append(
                f"WinPE RAM disk {image} is not GPT-partitioned: LBA1 holds "
                f"{gpt_signature!r}, expected b'EFI PART'. A flat FAT image "
                "cannot publish the VirtualDisk/HD(1,GPT) child Mu requires, "
                "so the target would silently boot the internal ESP instead. "
                "Wrap it with tools/wrap-fat-ramdisk-gpt.py."
            )
        return errors

    def _command(
        self,
        profile: str,
        *,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        validate=False,
    ) -> list[str]:
        m1n1_artifacts, mu_artifacts = self._artifact_paths(
            profile, m1n1_artifacts, mu_artifacts
        )
        command = [
            str(self.target.boot_runner),
            "--no-uart-log",
            "--m1n1-artifacts", str(m1n1_artifacts),
            "--mu-artifacts", str(mu_artifacts),
        ]
        # The launcher already implements `--winpe-image FILE
        # --winpe-image-sha256 HEX`; it verifies the digest itself and appends
        # the prepared FAT RAM disk to the Mu payload. ABG has to actually
        # emit them, otherwise no RAM disk is ever published to Mu's BDS.
        if winpe_image is not None and winpe_image_sha256 is not None:
            command += [
                "--winpe-image", str(winpe_image),
                "--winpe-image-sha256", str(winpe_image_sha256),
            ]
        if validate:
            command.append("--validate-only")
        return command

    def _environment(
        self, profile: str | None = None, *, usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
    ) -> dict:
        env = os.environ.copy()
        source = Path(__file__).resolve().parents[1]
        env["PYTHONPATH"] = str(source) + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
        env["M1N1_DIR"] = str(self.config.m1n1)
        env["MU_DIR"] = str(self.config.mu)
        env["M1N1_PYTHON"] = str(self.config.python)
        env["M1N1_DEVICE"] = self.config.proxy_device
        env["MU_UART_DEVICE"] = self.config.vuart_device
        env["AURORADBG_M1N1_CONTROL_SOCKET"] = str(self.config.control_socket)
        env["AURORADBG_DRIVERS"] = str(self.config.drivers)
        if self.config.usb4_bootkc is not None:
            env["AURORADBG_USB4_BOOTKC"] = str(self.config.usb4_bootkc)
        env["WINDOWS_DEBUG_MODULE"] = str(Path(__file__).with_name("m1n1_plugin.py"))
        # These Mu profiles publish DRT0 and the BCM4388 functions. Their
        # required post-hv.init PCIe + SID-1 setup lives in the compact ABG
        # preload; a non-wireless profile must leave those rails untouched.
        wireless_profiles = {
            "wireless",
            "gpu-wireless",
            "ans-gpu-wireless",
            "ans-gpu-wireless-no-xhc2",
            "ans-wireless",
            "ans-live",
            "ans-noacpi-gpu-wireless",
            "ans-gpu-wireless-media",
            "internal-storage",
        }
        env["AURORADBG_WIRELESS"] = (
            "1" if profile in wireless_profiles else "0"
        )
        # ABG owns a compact, side-effect-filtered snapshot of the managed
        # kernel readers. No boot path depends on the old driver checkout.
        # This image's running PE is age 1 while the same-GUID public PDB is
        # age 6. Exact matches remain exact; this only permits explicitly
        # labelled public-name corroboration when the ages differ.
        env["WINDOWS_KERNEL_SYMBOL_MODE"] = "public-corroboration"
        xhc2_hidden = bool(profile and profile.endswith("-no-xhc2"))
        if usb3_right is None:
            usb3_right = not xhc2_hidden
        elif xhc2_hidden:
            # Fail-safe for direct RPC/API callers: a hidden controller must
            # never cause its PHY/PIPE handoff to be armed.
            usb3_right = False
        env["AURORADBG_USB3_RIGHT"] = "1" if usb3_right else "0"
        # Left USB4 tunnel is a DIFFERENT transport from left direct USB3,
        # not a stronger version of it.  They drive different PIPE mux values
        # (0x11 vs 0x08) on the same port and are mutually exclusive; the
        # dual-port end state is USB4 left + direct USB3 right.
        #
        # Plumbed explicitly all the way to the child environment rather than
        # inferred from the profile name, because a knob that is accepted at
        # the CLI but never reaches _command() validates clean and silently
        # does nothing.
        if usb3_left and usb4_left:
            raise ValueError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY"
            )
        env["AURORADBG_USB3_LEFT"] = "1" if usb3_left else "0"
        env["AURORADBG_USB4_LEFT"] = "1" if usb4_left else "0"
        # The compact preload above is the sole owner of these handoffs.
        env["NTASI_ATCPHY_ARM_GUEST_USB3"] = env["AURORADBG_USB3_RIGHT"]
        env["NTASI_ATCPHY_PIPE_POLICY"] = "defer"
        return env

    def validate(
        self,
        profile: str,
        *,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
    ) -> dict:
        mu_artifacts = self._pin_left_usb3_artifact(
            profile, mu_artifacts,
            usb3_right=usb3_right, usb3_left=usb3_left, usb4_left=usb4_left,
        )
        m1n1_artifacts, mu_artifacts = self._artifact_paths(
            profile, m1n1_artifacts, mu_artifacts
        )
        env = self._environment(
            profile, usb3_right=usb3_right, usb3_left=usb3_left, usb4_left=usb4_left
        )
        contract_errors = self._winpe_errors(winpe_image, winpe_image_sha256)
        contract_errors.extend(self._source_contract_errors(env))
        contract_errors.extend(self._mu_usb3_contract_errors(mu_artifacts, env))
        contract_errors.extend(
            self._left_usb3_acceptance_errors(profile, mu_artifacts, env)
        )
        if contract_errors:
            return {
                "valid": False,
                "status": 2,
                "output": "Boot source contract: FAIL\n" + "\n".join(
                    f"- {error}" for error in contract_errors
                ) + "\n",
            }
        completed = subprocess.run(
            self._command(
                profile,
                m1n1_artifacts=m1n1_artifacts,
                mu_artifacts=mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                validate=True,
            ), cwd=self.config.drivers,
            env=env, check=False, capture_output=True, text=True,
        )
        return {"valid": completed.returncode == 0, "status": completed.returncode, "output": completed.stdout + completed.stderr}

    def _left_usb3_acceptance_errors(
        self, profile: str, mu_artifacts: Path, env: dict,
    ) -> list[str]:
        """Fail before launcher execution unless the first candidate is exact."""
        candidate = self.target.left_usb3_acceptance
        if (
            candidate is None
            or profile != candidate.profile
            or env.get("AURORADBG_USB3_LEFT") != "1"
            or env.get("AURORADBG_USB3_RIGHT") != "0"
        ):
            return []
        if Path(mu_artifacts).resolve() != candidate.mu_artifacts.resolve():
            return [
                "left USB3 first acceptance is pinned to "
                f"{candidate.mu_artifacts}; refusing {mu_artifacts}"
            ]
        manifest_path = Path(mu_artifacts) / "manifest.json"
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            firmware_record = manifest["firmware"]
            relative = Path(firmware_record["path"])
            if relative.is_absolute() or ".." in relative.parts:
                raise ValueError("firmware path is not output-root relative")
            output_root = manifest_path.parent.parent.resolve()
            firmware = (output_root / relative).resolve()
            firmware.relative_to(output_root)
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            recorded = firmware_record["sha256"]
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError) as exc:
            return [f"left USB3 acceptance candidate cannot be verified: {exc}"]
        if recorded != candidate.firmware_sha256 or digest != candidate.firmware_sha256:
            return [
                "left USB3 acceptance FD SHA-256 mismatch: expected "
                f"{candidate.firmware_sha256}, manifest records {recorded}, "
                f"file hashes to {digest}"
            ]
        return []

    @staticmethod
    def _mu_usb3_contract_errors(mu_artifacts: Path, env: dict) -> list[str]:
        """Bind an armed m1n1 PHY set to the exact sealed Mu PIPE mask."""
        expected = 0
        if env.get("AURORADBG_USB3_LEFT", "0") == "1":
            expected |= 0x2
        if env.get("AURORADBG_USB3_RIGHT", "0") == "1":
            expected |= 0x4
        if expected == 0:
            return []
        manifest_path = Path(mu_artifacts) / "manifest.json"
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            actual = manifest["build"]["pcds"][
                "PcdAppleUsb3PipeSwitchPortMask"
            ]
            policy = manifest["profile"]["baseline_capabilities"][
                "usb3_deferred_pipe_switch_port_mask"
            ]
            reset_contract = manifest["profile"]["baseline_capabilities"][
                "usb_dwc3_reset_dart_handoff"
            ]
            if isinstance(actual, str):
                actual = int(actual, 0)
            else:
                actual = int(actual)
            if isinstance(policy, str):
                policy = int(policy, 0)
            else:
                policy = int(policy)
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError) as exc:
            return [
                "USB3 handoff requires a sealed Mu artifact recording "
                "profile.baseline_capabilities.usb3_deferred_pipe_switch_port_mask "
                "and usb_dwc3_reset_dart_handoff, plus "
                "build.pcds.PcdAppleUsb3PipeSwitchPortMask "
                f"in {manifest_path}: {exc}"
            ]
        if reset_contract != "m1n1_reset_clamped_mu_dart_bypass_release_v1":
            return [
                "USB3 handoff requires Mu to verify both USB DARTs before "
                "releasing m1n1's reset+clamp; artifact records "
                f"{reset_contract!r} in {manifest_path}"
            ]
        if policy != expected or actual != expected:
            return [
                "USB3 handoff/Mu artifact mismatch: m1n1 will arm port mask "
                f"{expected:#x}, but {manifest_path} seals policy {policy:#x} "
                f"and build PIPE mask {actual:#x}"
            ]
        return []

    def _source_contract_errors(self, env: dict) -> list[str]:
        requirements = []
        if env.get("AURORADBG_USB3_RIGHT", "0") == "1" or env.get(
            "AURORADBG_USB3_LEFT", "0"
        ) == "1":
            requirements.extend([
                ("P_ATCPHY_READ_LINK_STATE", self.config.m1n1 / "src" / "proxy.h",
                 "the negotiated CD3217 link-state opcode"),
                ("ATCPHY_PIPE_POLICY_DEFER", self.config.m1n1 / "src" / "atcphy.h",
                 "the deferred PIPE-switch policy ABI"),
            ])
        if env.get("AURORADBG_WIRELESS", "0") == "1":
            requirements.extend([
                ("P_PCIE_WIRELESS_INIT", self.config.m1n1 / "src" / "proxy.h",
                 "the wireless PCIe bring-up opcode"),
                ("P_WIRELESS_HANDOFF_INIT", self.config.m1n1 / "src" / "proxy.h",
                 "the wireless SID-1 handoff opcode"),
                ("derive_agreed_reservation",
                 self.config.m1n1 / "proxyclient" / "m1n1" / "wireless_handoff.py",
                 "the m1n1/Mu reservation agreement helper"),
            ])
        errors = []
        for token, source, description in requirements:
            if not source.is_file() or token not in source.read_text(encoding="utf-8"):
                errors.append(
                    f"selected ABG boot profile requires {description} "
                    f"({token}) in {source}"
                )
        return errors

    def start(
        self,
        profile: str,
        *,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
    ) -> dict:
        with self._lock:
            if self._process and self._process.poll() is None:
                raise BusyError(f"boot already active as pid {self._process.pid}")
            owners = external_proxy_owners()
            if owners:
                # A managed paused guest can be shut down explicitly by the
                # operator. Starting a new boot never steals an unmanaged TTY.
                raise BusyError(
                    "an existing run_guest owns the target; use `abg hv reboot` "
                    "or explicit `abg vdm reboot` recovery first"
                )
            mu_artifacts = self._pin_left_usb3_artifact(
                profile, mu_artifacts,
                usb3_right=usb3_right, usb3_left=usb3_left, usb4_left=usb4_left,
            )
            m1n1_artifacts, mu_artifacts = self._artifact_paths(
                profile, m1n1_artifacts, mu_artifacts
            )
            validation = self.validate(
                profile,
                m1n1_artifacts=m1n1_artifacts,
                mu_artifacts=mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                usb3_right=usb3_right,
                usb3_left=usb3_left,
                usb4_left=usb4_left,
            )
            if not validation["valid"]:
                raise RuntimeError(validation["output"])
            # The boot script reboots the resident proxy and then opens the
            # same endpoint to RAM-chainload m1n1. Merely disconnecting here
            # races the manager's auto-connect loop, so hold ownership
            # suspended for the entire launcher lifetime.
            self.m1n1.suspend()
            logs = self.config.state_dir / "logs"
            logs.mkdir(parents=True, exist_ok=True)
            log = logs / f"boot-{profile}-{time.strftime('%Y%m%d-%H%M%S')}.log"
            master, slave = pty.openpty()
            try:
                process = subprocess.Popen(
                    self._command(
                        profile,
                        m1n1_artifacts=m1n1_artifacts,
                        mu_artifacts=mu_artifacts,
                        winpe_image=winpe_image,
                        winpe_image_sha256=winpe_image_sha256,
                    ), cwd=self.config.drivers,
                    env=self._environment(
                        profile,
                        usb3_right=usb3_right,
                        usb3_left=usb3_left,
                        usb4_left=usb4_left,
                    ),
                    stdin=slave, stdout=slave, stderr=slave, close_fds=True, start_new_session=True,
                )
            except Exception:
                os.close(master)
                os.close(slave)
                self.m1n1.resume()
                raise
            os.close(slave)
            self._process = process
            # When a RAM disk is requested it is the ONLY intended boot target.
            # Mu's BDS otherwise falls through to the internal ESP, which today
            # boots a known-broken BCD: ~31 s recovery screen, guest
            # self-SYSTEM_OFF, an HV that cannot pause, a VDM reboot and an
            # orphaned launcher -- minutes of cost that also disguises a RAM
            # disk defect as a BCD problem.
            self._winpe_requested = winpe_image is not None
            self._winpe_abort_sent = False
            self.run = BootRun(profile, process.pid, time.time(), log)
            if self.events:
                self.events.publish("boot.started", self.status())
            threading.Thread(target=self._drain, args=(master, process, log), daemon=True).start()
            return self.status()

    def _drain(self, master: int, process: subprocess.Popen, log: Path):
        buffer = ""
        with log.open("ab", buffering=0) as output:
            try:
                while True:
                    try:
                        data = os.read(master, 65536)
                    except OSError:
                        break
                    if not data:
                        break
                    output.write(data)
                    decoded = data.decode("utf-8", "replace")
                    if self.events:
                        for line in decoded.splitlines():
                            if line:
                                self.events.publish("m1n1.output", {"line": line, "log": str(log)})
                    buffer = (buffer + decoded)[-256_000:]
                    self._classify(buffer)
                    self._abort_lost_ramdisk(decoded, log)
            finally:
                os.close(master)
                returncode = process.wait()
                self.m1n1.resume()
                if self.run and self.run.pid == process.pid:
                    with self._changed:
                        self.run.returncode = returncode
                        if self.run.outcome is None:
                            self.run.outcome = "launcher-exited"
                        self.run.state = "finished"
                        self._changed.notify_all()
                    if self.events:
                        self.events.publish("boot.finished", self.status(), level="error" if returncode else "info")

    # Mu emits these once BootRamdiskHelperDxe has given up on the appended
    # image; BDS then silently falls through to the internal ESP.
    WINPE_LOST_MARKERS = (
        "cannot recursively connect RAM disk",
        "exact GPT data-partition child was not produced",
        "multiple matching GPT partition children",
        "appended header signature not found",
        "appended ramdisk rejected",
    )
    # BDS abandoning the RAM disk for the internal ESP.
    #
    # These must be UNAMBIGUOUS. `segoe_slboot.ttf`, `segmono_boot.ttf` and
    # `[Bds] Connect ConIn failed` are NOT: the Windows Boot Manager loads
    # those fonts and logs that ConIn message whichever volume it booted from,
    # including a successful RAM-disk boot. Treating them as fall-through
    # aborted a working WinPE boot. Only an explicit internal-ESP identity
    # counts.
    WINPE_FALLTHROUGH_MARKERS = (
        "9D456750-72CB-4DFF-A9EE-7EF20951BEF3",  # measured internal ESP GUID
        "[Bds]Booting Internal Storage",
    )
    # The RAM disk's own boot file failing to resolve: BDS prints
    # `Expand VirtualDisk(...)/... -> <null string>`. Requires both fragments
    # on one line so an unrelated null expansion cannot trip it.
    WINPE_NULL_EXPANSION_FRAGMENTS = ("VirtualDisk", "<null")

    def observe_console_line(self, line: str) -> None:
        """Watch Mu's firmware console for a lost RAM disk.

        BDS/BootRamdiskHelperDxe progress only ever appears on the vUART
        console stream; the launcher PTY that `_drain` reads never carries it.
        Hooking only `_drain` is why the first version of this guard could
        never fire.
        """
        run = self.run
        if run is None or run.state == "finished":
            return
        self._abort_lost_ramdisk(line, run.log)

    def _abort_lost_ramdisk(self, decoded: str, log: Path):
        """Stop the run the moment a requested RAM disk is known to be lost.

        Letting BDS continue costs a full internal-ESP Windows attempt: a
        ~31 s bright recovery screen, a guest self-SYSTEM_OFF, an HV that
        cannot enter a controllable pause, a VDM reboot, and an orphaned
        launcher. None of that teaches us anything once the RAM disk is gone,
        and it masks a ramdisk defect as a BCD failure.
        """
        if not getattr(self, "_winpe_requested", False):
            return
        if getattr(self, "_winpe_abort_sent", False):
            return
        matched = next(
            (m for m in self.WINPE_LOST_MARKERS if m in decoded),
            None,
        ) or next(
            (m for m in self.WINPE_FALLTHROUGH_MARKERS if m in decoded),
            None,
        )
        if matched is None and all(
            fragment in decoded
            for fragment in self.WINPE_NULL_EXPANSION_FRAGMENTS
        ):
            matched = "VirtualDisk boot file expanded to <null string>"
        if matched is None:
            return
        self._winpe_abort_sent = True
        detail = {
            "marker": matched,
            "log": str(log),
            "reason": (
                "a WinPE RAM disk was pinned for this boot but Mu could not "
                "publish/select it; refusing to let BDS fall through to the "
                "internal ESP"
            ),
        }
        with self._changed:
            if self.run and self.run.outcome is None:
                self.run.outcome = "winpe-ramdisk-lost"
                self.run.detail = detail
                self._changed.notify_all()
        if self.events:
            self.events.publish("boot.winpe.lost", detail, level="error")
        self.reap_launcher()

    def _classify(self, text: str):
        if not self.run:
            return
        for stage, markers, message in MILESTONES:
            if stage in self.run.milestones or not any(marker in text for marker in markers):
                continue
            self.run.milestones.add(stage)
            if self.events:
                self.events.publish("boot.progress", {
                    "stage": stage,
                    "message": message,
                    "pid": self.run.pid,
                    "log": str(self.run.log),
                })

        # A PSCI hold is followed by m1n1's ordinary SMC exception dump. It is
        # a lifecycle boundary, not a guest fault. Wait for explicit request
        # text/ID so a chunk ending at "PSCI SYSTEM HOLD" cannot guess reset,
        # then make this result terminal against the trailing exception text.
        if self.run.outcome == "reset-hold":
            return
        requested = _psci_reset_request(text)
        if requested is not None and self.run.outcome not in (
            "bugcheck", "guest-exception", "hv-panic"
        ):
            with self._changed:
                self.run.outcome = "reset-hold"
                self.run.state = "paused"
                self.run.detail = {"requested": requested}
                self._changed.notify_all()
            if self.events:
                self.events.publish("boot.outcome", self.status(), level="info")
            if self.on_outcome:
                threading.Thread(
                    target=self.on_outcome, args=("reset-hold", self.status()),
                    name="boot-outcome", daemon=True,
                ).start()
            return
        for outcome, markers in OUTCOMES:
            if any(marker in text for marker in markers):
                if self.run.outcome == outcome:
                    return
                with self._changed:
                    self.run.outcome = outcome
                    self.run.state = "paused" if outcome != "windows" else "running"
                    self._changed.notify_all()
                if self.events:
                    level = "info" if outcome in ("windows", "reset-hold") else "error"
                    self.events.publish("boot.outcome", self.status(), level=level)
                if self.on_outcome:
                    threading.Thread(
                        target=self.on_outcome, args=(outcome, self.status()),
                        name="boot-outcome", daemon=True,
                    ).start()
                return
        # Classification receives a rolling terminal buffer repeatedly.  Once
        # an outcome has been established, an unrelated later chunk must not
        # regress the externally visible state back to ``booting``.  This is
        # especially important while m1n1 deliberately holds a bugcheck/reset
        # for evidence collection.
        if self.run.outcome is None:
            self.run.state = "booting"

    def tail(self, lines=80) -> dict:
        if not self.run or not self.run.log.exists():
            return {"lines": [], "log": None}
        content = self.run.log.read_text(encoding="utf-8", errors="replace").splitlines()
        return {"lines": content[-lines:], "log": str(self.run.log)}

    def mark_windows(self, banner: str) -> None:
        with self._changed:
            if not self.run or self.run.state == "finished":
                return
            self.run.outcome = "windows"
            self.run.state = "running"
            self.run.detail = {"banner": banner}
            self._changed.notify_all()

    def wait(self, timeout=600) -> dict:
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.outcome is None and self.run.state != "finished":
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(f"boot did not reach a terminal state within {timeout}s")
                self._changed.wait(remaining)
            return self.status()

    def wait_for_outcome(self, outcomes, timeout=180) -> dict:
        """Wait for a new lifecycle boundary without polling or fixed sleeps."""
        outcomes = frozenset(outcomes)
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.outcome not in outcomes:
                if self.run.state == "finished":
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(
                        f"guest did not reach {', '.join(sorted(outcomes))} "
                        f"within {timeout}s"
                    )
                self._changed.wait(remaining)
            status = self.status()
            if status.get("outcome") not in outcomes:
                raise RuntimeError(
                    f"guest ended as {status.get('outcome') or status.get('state')}, "
                    f"expected one of {', '.join(sorted(outcomes))}"
                )
            return status

    def reap_launcher(self, grace=5.0) -> dict:
        """Terminate a launcher that can no longer make progress.

        Only the VDM-reboot recovery path uses this. That path resets the
        target's UART out from under the running launcher, so the launcher
        and its ``run_guest`` child block forever on a proxy that will never
        answer. Waiting merely strands ``external_owners``, which in turn
        blocks re-adopting the proxy and blocks any pending source reload.

        The launcher is spawned with ``start_new_session=True``, so the whole
        tree is reaped through its process group.
        """
        process = self._process
        if process is None or process.poll() is not None:
            return {"reaped": False, "reason": "launcher already exited"}
        pid = process.pid
        try:
            group = os.getpgid(pid)
        except ProcessLookupError:
            return {"reaped": False, "reason": "launcher already exited"}
        escalated = False
        for signal_number in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(group, signal_number)
            except ProcessLookupError:
                break
            try:
                process.wait(timeout=grace)
                break
            except subprocess.TimeoutExpired:
                escalated = signal_number is signal.SIGTERM
        result = {
            "reaped": True, "pid": pid, "group": group, "escalated": escalated,
        }
        if self.events:
            self.events.publish("boot.launcher.reaped", result, level="error")
        return result

    def wait_finished(self, timeout=90) -> dict:
        """Wait for the active launcher process to release the target."""
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.state != "finished":
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(
                        f"boot launcher did not exit within {timeout:g}s"
                    )
                self._changed.wait(remaining)
            return self.status()

    def status(self) -> dict:
        if not self.run:
            return {"state": "idle", "profiles": self.list_profiles()}
        return {
            "state": self.run.state, "profile": self.run.profile, "pid": self.run.pid,
            "started_at": self.run.started_at, "log": str(self.run.log),
            "outcome": self.run.outcome, "returncode": self.run.returncode,
            "detail": self.run.detail,
        }
