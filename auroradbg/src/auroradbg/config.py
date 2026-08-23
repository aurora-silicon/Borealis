# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import os
import tomllib
from dataclasses import asdict, dataclass, fields
from pathlib import Path
from typing import Any


_LOCAL_ENV_KEYS = frozenset({
    "AURORADBG_TARGET", "AURORADBG_SSH_HOST", "AURORADBG_SERIAL_AGENT",
})


def _workspace_from_source(source: Path | None = None) -> Path:
    """Find the checkout root across standalone and nested ABG layouts."""
    source = (source or Path(__file__)).resolve()
    for candidate in source.parents:
        if (
            (candidate / "m1n1").is_dir()
            and (candidate / "mu").is_dir()
            and (candidate / "AuroraSilicon" / "targets").is_dir()
        ):
            return candidate
    # Source distributions may be inspected before sibling repositories are
    # populated. Preserve the original standalone layout as a fallback.
    return source.parents[3]


def _read_local_env(path: Path) -> dict[str, str]:
    """Read the small, ignored set of ABG settings supported from ``.env``.

    This is intentionally not a general dotenv loader: unrelated workspace
    secrets never enter the process environment, and explicit process values
    continue to take precedence.
    """
    if not path.is_file():
        return {}

    values: dict[str, str] = {}
    for line_number, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("export "):
            line = line[len("export "):].lstrip()
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        key = key.strip()
        if key not in _LOCAL_ENV_KEYS:
            continue
        value = value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
            value = value[1:-1]
        if not value:
            raise ValueError(f"{path}:{line_number}: {key} must not be empty")
        values[key] = value
    return values


def _available_targets(workspace: Path) -> tuple[str, ...]:
    root = workspace / "AuroraSilicon" / "targets"
    if not root.is_dir():
        return ()
    return tuple(sorted(
        candidate.name
        for candidate in root.iterdir()
        if candidate.is_dir() and (candidate / "target.json").is_file()
    ))


def _discover_serial_pair() -> tuple[str, str]:
    """Resolve the CDC proxy/vUART pair without pinning one Mac's USB serial."""
    candidates = sorted(Path("/dev").glob("cu.usbmodem*"))
    by_name = {candidate.name: candidate for candidate in candidates}
    pairs = []
    for candidate in candidates:
        if not candidate.name.endswith("1"):
            continue
        peer = by_name.get(candidate.name[:-1] + "3")
        if peer is not None:
            pairs.append((str(candidate), str(peer)))
    if len(pairs) == 1:
        return pairs[0]
    return (
        "/dev/cu.auroradbg-proxy-unresolved",
        "/dev/cu.auroradbg-vuart-unresolved",
    )



def _discover_usb4_bootkc():
    """Locate a BootKC carrying the Type5 ACIO firmware, or None."""
    try:
        from .usb4_firmware import discover_bootkc
        return discover_bootkc()
    except Exception:
        return None

@dataclass(slots=True)
class Config:
    workspace: Path
    m1n1: Path
    mu: Path
    drivers: Path
    proxy_device: str
    vuart_device: str
    socket: Path
    control_socket: Path
    state_dir: Path
    vdm_socket: Path
    python: Path
    target: str
    usb4_bootkc: Path | None = None
    auto_connect: bool = True
    proxy_poll_seconds: float = 1.0
    serial_poll_seconds: float = 1.0
    # SSH is preferred for windows run/ps/push/pull when the guest is up. It
    # is deliberately a separate setting from `target`: `target` names the
    # hardware profile, this names an ssh_config Host. Setting it empty, or
    # ssh_enabled = false, pins every operation back onto the serial agent.
    ssh_host: str = ""
    ssh_enabled: bool = True
    ssh_connect_timeout: int = 5
    # The Windows serial agent can be absent by design: disabling the guest's
    # serial driver (it interferes with other work) leaves the vUART with
    # nothing answering REQ frames. When false, ABG never sends a request to
    # the agent and never waits on one -- `windows` calls fail immediately
    # with a clear reason instead of burning the per-request idle timeout --
    # and boot readiness comes from the SSH poll below rather than from the
    # agent's "AGENT READY" banner, which can never arrive. The vUART is still
    # read, so the Mu/Windows console log is unaffected.
    serial_agent_enabled: bool = True
    # Seconds between guest SSH reachability probes used to declare Windows
    # ready. This is the only readiness signal that survives a disabled serial
    # agent, so it is a steady poll rather than a one-shot check.
    ssh_ready_poll_seconds: float = 2.0

    def refresh_unresolved_serial_pair(self) -> bool:
        """Adopt a newly enumerated CDC pair after daemon startup.

        This only replaces discovery sentinels. Explicit config and a pair
        already discovered at startup remain stable.
        """
        unresolved = (
            self.proxy_device.endswith("auroradbg-proxy-unresolved")
            or self.vuart_device.endswith("auroradbg-vuart-unresolved")
        )
        if not unresolved:
            return False
        proxy, vuart = _discover_serial_pair()
        if proxy.endswith("auroradbg-proxy-unresolved"):
            return False
        self.proxy_device, self.vuart_device = proxy, vuart
        return True

    @classmethod
    def defaults(
        cls, *, target: str | None = None, workspace: Path | str | None = None
    ) -> "Config":
        workspace = Path(
            workspace or os.environ.get("AURORADBG_WORKSPACE", _workspace_from_source())
        ).expanduser()
        local_env = _read_local_env(workspace / ".env")
        target = target or os.environ.get("AURORADBG_TARGET") or local_env.get(
            "AURORADBG_TARGET"
        )
        if not target:
            available = _available_targets(workspace)
            detail = f" Available targets: {', '.join(available)}." if available else ""
            raise ValueError(
                "Aurora target is not configured. Set AURORADBG_TARGET, add "
                "AURORADBG_TARGET=<target> to the workspace .env, or set target "
                f"in auroradbg config.toml.{detail}"
            )
        uid = os.getuid()
        state_dir = Path.home() / "Library" / "Application Support" / "AuroraDbg"
        m1n1 = workspace / "m1n1"
        tool_python = workspace / "auroradbg" / ".venv" / "bin" / "python"
        bundled_python = m1n1 / ".venv" / "bin" / "python"
        python = tool_python if tool_python.exists() else (
            bundled_python if bundled_python.exists() else Path(os.sys.executable)
        )
        python = Path(os.environ.get("PYTHON", python))
        drivers = workspace / "AuroraSilicon"
        discovered_proxy, discovered_vuart = _discover_serial_pair()
        return cls(
            workspace=workspace,
            m1n1=m1n1,
            mu=workspace / "mu",
            drivers=drivers,
            proxy_device=os.environ.get(
                "AURORADBG_PROXY_DEVICE", discovered_proxy
            ),
            vuart_device=os.environ.get(
                "AURORADBG_VUART_DEVICE", discovered_vuart
            ),
            socket=Path(os.environ.get("AURORADBG_SOCKET", f"/tmp/auroradbg-{uid}.sock")),
            control_socket=Path(
                os.environ.get("AURORADBG_CONTROL_SOCKET", f"/tmp/auroradbg-hv-{uid}.sock")
            ),
            state_dir=state_dir,
            vdm_socket=Path(os.environ.get("AURORADBG_VDM_SOCKET", "/var/run/auroradbg-vdm.sock")),
            python=python,
            # An unset value used to leave this None, which silently disabled
            # the Type5 firmware-load path on hardware no matter how correct
            # the m1n1 side was.  Fall back to a discovered BootKC instead.
            usb4_bootkc=(
                Path(os.environ["AURORADBG_USB4_BOOTKC"]).expanduser()
                if os.environ.get("AURORADBG_USB4_BOOTKC")
                else _discover_usb4_bootkc()
            ),
            target=target,
            ssh_host=os.environ.get(
                "AURORADBG_SSH_HOST", local_env.get("AURORADBG_SSH_HOST", target)
            ),
            ssh_enabled=os.environ.get("AURORADBG_SSH", "1") not in ("0", "false", "no"),
            serial_agent_enabled=os.environ.get(
                "AURORADBG_SERIAL_AGENT",
                local_env.get("AURORADBG_SERIAL_AGENT", "1"),
            ) not in ("0", "false", "no"),
        )

    @classmethod
    def load(cls, path: Path | None = None) -> "Config":
        path = path or Path(os.environ.get(
            "AURORADBG_CONFIG", Path.home() / ".config" / "auroradbg" / "config.toml"
        ))
        values: dict[str, Any] = {}
        if path.exists():
            raw = tomllib.loads(path.read_text(encoding="utf-8"))
            values = dict(raw.get("auroradbg", raw))
        cfg = cls.defaults(target=values.get("target"), workspace=values.get("workspace"))
        path_names = {
            "workspace", "m1n1", "mu", "drivers", "socket", "control_socket",
            "state_dir", "vdm_socket", "python",
            "usb4_bootkc",
        }
        valid = {field.name for field in fields(cfg)}
        unknown = sorted(set(values) - valid)
        if unknown:
            raise ValueError(f"unknown config keys: {', '.join(unknown)}")
        for name, value in values.items():
            setattr(cfg, name, Path(value).expanduser() if name in path_names and value is not None else value)
        return cfg

    def public(self) -> dict[str, Any]:
        result = asdict(self)
        return {key: str(value) if isinstance(value, Path) else value for key, value in result.items()}
