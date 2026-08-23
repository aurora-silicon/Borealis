# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import os
import plistlib
import subprocess
import sys
from pathlib import Path

from .config import Config

LABEL = "org.aurorasilicon.auroradbg"
SERVICE_PATH = ":".join((
    "/opt/homebrew/bin",
    "/opt/homebrew/sbin",
    "/usr/local/bin",
    "/usr/bin",
    "/bin",
    "/usr/sbin",
    "/sbin",
))


class ServiceInstaller:
    def __init__(self, config: Config):
        self.config = config
        self.plist = Path.home() / "Library" / "LaunchAgents" / f"{LABEL}.plist"

    def install(self, config_path: Path | None = None) -> dict:
        # The daemon owns run_guest's PTY. Replacing it during a managed boot
        # closes that PTY and ends the hypervisor session, so fail explicitly
        # instead of silently dropping a running Windows guest.
        try:
            from .client import Client

            boot = Client(self.config, autostart=False).request("boot.status", timeout=2)
        except Exception:
            boot = None
        if boot and boot.get("state") not in ("idle", "finished"):
            raise RuntimeError(
                f"refusing to reinstall auroradbg during an active {boot.get('state')} boot; "
                "shut down Windows or stop the managed boot first"
            )
        source = Path(__file__).resolve().parents[1]
        arguments = [sys.executable, "-m", "auroradbg.daemon"]
        if config_path:
            arguments.extend(["--config", str(config_path.resolve())])
        self.config.state_dir.mkdir(parents=True, exist_ok=True)
        payload = {
            "Label": LABEL,
            "ProgramArguments": arguments,
            "EnvironmentVariables": {
                "PYTHONPATH": str(source),
                "AURORADBG_WORKSPACE": str(self.config.workspace),
                "PATH": SERVICE_PATH,
            },
            "RunAtLoad": True,
            "KeepAlive": {"SuccessfulExit": False},
            "ProcessType": "Interactive",
            "StandardOutPath": str(self.config.state_dir / "daemon.log"),
            "StandardErrorPath": str(self.config.state_dir / "daemon.log"),
        }
        self.plist.parent.mkdir(parents=True, exist_ok=True)
        self.plist.write_bytes(plistlib.dumps(payload, fmt=plistlib.FMT_XML, sort_keys=False))
        domain = f"gui/{os.getuid()}"
        subprocess.run(
            ["/bin/launchctl", "bootout", domain, str(self.plist)],
            check=False,
            capture_output=True,
        )
        completed = subprocess.run(
            ["/bin/launchctl", "bootstrap", domain, str(self.plist)],
            check=False, capture_output=True, text=True,
        )
        if completed.returncode:
            raise RuntimeError(completed.stderr or completed.stdout)
        return {"installed": True, "label": LABEL, "plist": str(self.plist)}

    def uninstall(self) -> dict:
        domain = f"gui/{os.getuid()}"
        subprocess.run(
            ["/bin/launchctl", "bootout", domain, str(self.plist)],
            check=False,
            capture_output=True,
        )
        existed = self.plist.exists()
        self.plist.unlink(missing_ok=True)
        return {"installed": False, "removed": existed, "plist": str(self.plist)}

    def status(self) -> dict:
        completed = subprocess.run(
            ["/bin/launchctl", "print", f"gui/{os.getuid()}/{LABEL}"],
            check=False, capture_output=True, text=True,
        )
        return {
            "installed": self.plist.exists(), "loaded": completed.returncode == 0,
            "label": LABEL, "plist": str(self.plist),
        }
