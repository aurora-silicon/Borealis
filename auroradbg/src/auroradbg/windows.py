from __future__ import annotations

import hashlib
import json
import re
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path, PureWindowsPath

from .hv_client import HVClient
from .errors import RpcError
from .serial_agent import AgentRequestTimeout, SerialAgentManager
from .ssh_transport import SshTransport, SshUnavailable


# The currently deployed dpush receiver keeps its historical guest path. This
# is a wire/deployment compatibility detail, not ABG branding.
LEGACY_XRECV = r"C:\NTASI\xrecv.ps1"


# Read-only guest-side snapshot for failures that cross the PnP, BTHX, inbox
# Bluetooth, and Settings application boundaries. Keeping this as a managed
# command makes the evidence repeatable without asking an operator to assemble
# a long sequence of ad-hoc PowerShell commands while the failure is live.
BLUETOOTH_DIAGNOSTIC_PS = r"""
$ErrorActionPreference = 'Stop'
$since = (Get-Date).AddDays(-7)
$devicePattern = 'Apple BCM|BCM4388|Bluetooth|BTH\\|VEN_14E4&DEV_5F7[12]|ACPI\\NTAS0011'

function Read-Probe([scriptblock] $Body) {
    try { @(& $Body) }
    catch { @([pscustomobject]@{ error = $_.Exception.Message }) }
}

function Convert-RegistryValue($Value) {
    if ($Value -is [byte[]]) {
        return [pscustomobject]@{
            type = 'REG_BINARY'
            length = $Value.Length
            base64 = [Convert]::ToBase64String($Value)
        }
    }
    return $Value
}

$devices = Read-Probe {
    Get-CimInstance Win32_PnPEntity |
        Where-Object {
            $_.PNPDeviceID -match $devicePattern -or
            $_.Name -match $devicePattern -or
            $_.Service -match 'AppleBcm|BTH'
        } |
        ForEach-Object {
            [pscustomobject]@{
                instance_id = $_.PNPDeviceID
                name = $_.Name
                service = $_.Service
                status = $_.Status
                problem = $_.ConfigManagerErrorCode
                class_guid = $_.ClassGuid
            }
        }
}

$drivers = Read-Probe {
    Get-CimInstance Win32_PnPSignedDriver |
        Where-Object {
            $_.DeviceID -match $devicePattern -or
            $_.DeviceName -match $devicePattern -or
            $_.DriverProviderName -match 'Aurora Silicon'
        } |
        ForEach-Object {
            [pscustomobject]@{
                instance_id = $_.DeviceID
                name = $_.DeviceName
                provider = $_.DriverProviderName
                version = $_.DriverVersion
                inf = $_.InfName
                date = $_.DriverDate
            }
        }
}

$serviceNames = @(
    'AppleDart', 'AppleBcmCommon', 'AppleBcmWifi', 'AppleBcmBluetooth',
    'BTHPORT', 'BthMini', 'bthserv', 'DeviceAssociationService'
)
$services = Read-Probe {
    Get-CimInstance Win32_Service |
        Where-Object { $serviceNames -contains $_.Name } |
        ForEach-Object {
            [pscustomobject]@{
                name = $_.Name
                state = $_.State
                start_mode = $_.StartMode
                exit_code = $_.ExitCode
                process_id = $_.ProcessId
            }
        }
    Get-CimInstance Win32_SystemDriver |
        Where-Object { $serviceNames -contains $_.Name } |
        ForEach-Object {
            [pscustomobject]@{
                name = $_.Name
                state = $_.State
                start_mode = $_.StartMode
                exit_code = $_.ExitCode
                path = $_.PathName
            }
        }
}

$registry = Read-Probe {
    foreach ($name in @('AppleDart', 'AppleBcmCommon', 'AppleBcmWifi',
                         'AppleBcmBluetooth', 'BTHPORT', 'BthMini')) {
        foreach ($suffix in @('', '\Parameters')) {
            $path = "HKLM:\SYSTEM\CurrentControlSet\Services\$name$suffix"
            if (-not (Test-Path -LiteralPath $path)) { continue }
            $item = Get-ItemProperty -LiteralPath $path
            $values = [ordered]@{}
            foreach ($property in $item.PSObject.Properties) {
                if ($property.Name -like 'PS*') { continue }
                $values[$property.Name] = Convert-RegistryValue $property.Value
            }
            [pscustomobject]@{ path = $path; values = $values }
        }
    }
}

$systemEvents = Read-Probe {
    $providers = 'BTHUSB|BTHMINI|BTHPORT|Microsoft-Windows-Bluetooth'
    Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $since } |
        Where-Object { $_.ProviderName -match $providers } |
        Select-Object -First 200 TimeCreated, ProviderName, Id, LevelDisplayName,
            Message
}

$applicationEvents = Read-Probe {
    Get-WinEvent -FilterHashtable @{
        LogName = 'Application'
        StartTime = $since
        Id = @(1000, 1001, 1002)
    } |
        Where-Object {
            $_.Message -match 'SystemSettings|DevicePairing|Bluetooth'
        } |
        Select-Object -First 100 TimeCreated, ProviderName, Id,
            LevelDisplayName, Message
}

[pscustomobject]@{
    schema = 1
    read_only = $true
    captured_utc = [DateTime]::UtcNow.ToString('o')
    devices = $devices
    drivers = $drivers
    services = $services
    registry = $registry
    system_events = $systemEvents
    application_events = $applicationEvents
} | ConvertTo-Json -Depth 8 -Compress
""".strip()


@dataclass(frozen=True, slots=True)
class Diagnostic:
    scope: str
    method: str
    description: str


DIAGNOSTICS = {
    "snapshot": Diagnostic("fault", "snapshot", "captured CPU context and best-effort stack trace"),
    "bugcheck": Diagnostic("fault", "bugcheck_hint", "classify the PSCI reset register window"),
    "modules": Diagnostic("debug", "win_modules", "list loaded kernel modules"),
    "threads": Diagnostic("debug", "win_threads", "list and score Windows threads"),
    "pnp": Diagnostic("debug", "win_pnp", "walk PnP devnodes"),
    "irq": Diagnostic("debug", "win_irq", "inspect Windows interrupt state"),
    "processes": Diagnostic("debug", "win_proclist", "list EPROCESS entries"),
    "process": Diagnostic("debug", "win_proc", "inspect an EPROCESS"),
    "cmdline": Diagnostic("debug", "win_cmdline", "read a process command line"),
    "usermods": Diagnostic("debug", "win_usermods", "list user-mode modules"),
    "vadmods": Diagnostic("debug", "win_vadmods", "walk executable VADs"),
    "trap": Diagnostic("debug", "win_trap", "decode a thread trap frame"),
    "exception": Diagnostic("debug", "win_exception_record", "decode exception records"),
    "usb-darts": Diagnostic("debug", "win_usb_darts", "inspect USB DART mappings"),
    "usb3": Diagnostic("storage", "controllers", "capture read-only xHCI/DWC3 state"),
    "xhci-left": Diagnostic("storage", "left_controller", "inspect the left boot xHCI/DWC3 controller"),
    "xhc2": Diagnostic("storage", "controller", "inspect the right xHCI/DWC3 controller"),
    "storage": Diagnostic("storage", "status", "inspect boot-storage guard state"),
    "uasp-module": Diagnostic("storage", "uasp_module", "confirm whether UASPStor.sys is loaded"),
    "ans": Diagnostic("debug", "win_ans_liveness", "guarded ANS liveness snapshot"),
    "wireless-dart": Diagnostic("debug", "win_wireless_dart", "inspect BCM4388 DART state"),
    "msi": Diagnostic("debug", "win_msi", "inspect MSI routing end to end"),
    "irq-arbiter": Diagnostic("debug", "win_irq_arbiter", "walk PnP IRQ arbiter state"),
    "aic-aliases": Diagnostic("debug", "win_aic_aliases", "inspect AIC HAL aliases"),
    "aic-state": Diagnostic("debug", "win_msi_aic_state", "read AIC MASK_SET/HW_STATE for a line range"),
    "aic-halext": Diagnostic("debug", "win_msi_halext", "read the AIC HAL extension's counters and step trace"),
    "cpu-states": Diagnostic("debug", "win_cpu_states", "capture all guest CPU states with symbols"),
    "exception-frame": Diagnostic("debug", "win_ef", "capture exception-frame evidence"),
    "framebuffer": Diagnostic("debug", "win_capture_framebuffer", "capture the Windows framebuffer"),
}


class WindowsFacade:
    # SSH is preferred for run/ps/push/pull whenever the guest is reachable:
    # it costs the guest essentially no CPU, and it has no framing, chunking
    # or CRC layer to desync. It is never mandatory. SSH does not exist until
    # the guest has finished bringing up networking, and on this target that
    # networking is itself under development, so the serial agent remains the
    # fallback for every operation and the sole authority for boot readiness.
    def __init__(
        self,
        hv: HVClient,
        serial: SerialAgentManager,
        ssh: SshTransport | None = None,
    ):
        self.hv = hv
        self.serial = serial
        self.ssh = ssh

    def _ssh_ready(self) -> bool:
        try:
            return bool(self.ssh and self.ssh.available())
        except Exception:
            return False

    def _resolve_transport(self, transport: str, allowed: tuple[str, ...]) -> str:
        """Pick a transport, preferring SSH but never requiring it."""
        if transport not in ("auto",) + allowed:
            raise ValueError(
                f"transport must be auto, {', '.join(allowed)}"
            )
        if transport != "auto":
            if transport == "ssh" and not self._ssh_ready():
                raise RuntimeError(
                    "SSH transport was requested but the guest is not "
                    "reachable over SSH; retry with --transport serial"
                )
            return transport
        if "ssh" in allowed and self._ssh_ready():
            return "ssh"
        if "proxy" in allowed and self._proxy_available():
            return "proxy"
        return "serial"

    def diagnostics(self) -> dict:
        response = self.hv.methods()
        catalog = response.get("value", response)
        available = {
            scope: {
                entry["name"]: entry for entry in entries
                if isinstance(entry, dict) and "name" in entry
            }
            for scope, entries in catalog.items()
            if isinstance(entries, list)
        }
        return {
            name: {
                "scope": item.scope,
                "method": item.method,
                "description": item.description,
                "available": item.method in available.get(item.scope, {}),
                "signature": available.get(item.scope, {})
                    .get(item.method, {})
                    .get("signature"),
            }
            for name, item in DIAGNOSTICS.items()
        }

    def diagnose(self, name: str, args=None, kwargs=None, *, timeout=180) -> dict:
        try:
            diagnostic = DIAGNOSTICS[name]
        except KeyError:
            raise ValueError(f"unknown diagnostic {name!r}; choose from {', '.join(sorted(DIAGNOSTICS))}") from None
        # A fault-driven pause is evidence and stays paused. For a healthy,
        # running guest we create a temporary pause and resume it exactly once.
        status = self.hv.status()
        try:
            if status.get("state") == "running":
                result = self._paused_call(
                    diagnostic.scope, diagnostic.method, args or [], kwargs or {}, timeout=timeout
                )
            else:
                result = self.hv.call(
                    diagnostic.scope, diagnostic.method, args or [], kwargs or {}, timeout=timeout
                )
        except RpcError as exc:
            if "not callable" in str(exc):
                raise RuntimeError(
                    f"diagnostic {name!r} is unavailable in the active preload; "
                    "run 'abg windows diagnostics' to inspect capabilities"
                ) from exc
            raise
        result["diagnostic"] = name
        result["description"] = diagnostic.description
        return result

    def powershell(self, command: str, *, slow=False, transport="auto") -> dict:
        # The deployed Windows PowerShell agent captures its success and error
        # streams, but Write-Host writes to the information stream. Redirect
        # every stream at the submitted script-block boundary so ABG returns
        # everything an interactive PowerShell invocation would display.
        wrapped = f"& {{\n{command}\n}} *>&1"
        chosen = self._resolve_transport(transport, ("ssh", "serial"))
        if chosen == "ssh":
            try:
                return {
                    "output": self.ssh.powershell(
                        wrapped, timeout=300 if slow else 60
                    ),
                    "transport": "ssh",
                }
            except SshUnavailable:
                if transport == "ssh":
                    raise
                # The link dropped between the probe and the call. Serial is
                # slower, but it is still there.
                self.ssh.invalidate()
        return {"output": self.serial.call(
            "PSL" if slow else "PS", wrapped,
            wait=300 if slow else 60,
            idle=300 if slow else 15,
        ), "transport": "serial"}

    def command(self, command: str, *, transport="auto") -> dict:
        chosen = self._resolve_transport(transport, ("ssh", "serial"))
        if chosen == "ssh":
            try:
                return {
                    "output": self.ssh.run(command, timeout=90),
                    "transport": "ssh",
                }
            except SshUnavailable:
                if transport == "ssh":
                    raise
                self.ssh.invalidate()
        return {
            "output": self.serial.call("RUN", command, wait=90, idle=15),
            "transport": "serial",
        }

    def bluetooth_diagnostics(self, *, transport="auto") -> dict:
        """Capture the guest-side Bluetooth/PnP/event state without mutation."""
        reply = self.powershell(
            BLUETOOTH_DIAGNOSTIC_PS, slow=True, transport=transport,
        )
        output = reply["output"]
        result = {
            "diagnostic": "bluetooth",
            "description": (
                "read-only BCM4388, BTHX, inbox Bluetooth, and Settings "
                "failure snapshot"
            ),
            "transport": reply["transport"],
        }
        try:
            result["value"] = json.loads(output.strip())
        except (json.JSONDecodeError, TypeError):
            # Preserve the exact agent response. PowerShell infrastructure
            # failures are often more useful than a secondary parser error.
            result["output"] = output
        return result

    def update_agent(self, local: Path) -> dict:
        local = local.expanduser().resolve(strict=True)
        if not local.is_file():
            raise ValueError(f"not a regular file: {local}")
        if not local.read_text(encoding="utf-8").strip():
            raise ValueError("replacement agent source is empty")
        # Hash the bytes that will actually land on disk, not the decoded
        # text: read_text() collapses CRLF to LF, so a CRLF agent used to
        # produce a `want` the guest's Get-FileHash could never match.
        want = hashlib.sha256(local.read_bytes()).hexdigest()
        generation = self.serial.agent_generation
        current = self.serial.call("INFO", wait=5, idle=3, attempts=1)
        target = self._discover_agent_path(current)
        candidate = target + ".next"
        staged_over = self._stage_agent(local, candidate)
        if re.search(r"(?:^|\s)UPDATE=1(?:\s|$)", current):
            try:
                response = self.serial.call(
                    "UPDATE", f"{candidate}\n{want}",
                    wait=60, idle=30, attempts=1,
                )
            except AgentRequestTimeout as exc:
                # UPDATE may close the process after committing the replacement
                # but before its final response drains. Never replay a mutation;
                # the next READY banner is the commit acknowledgement.
                if not exc.acknowledged:
                    raise
                response = "update acknowledged; final reply replaced by restart"
        else:
            response = self._bootstrap_agent_update(target, candidate, want)

        banner = self.serial.wait_for_new_agent(generation, 90)
        info = self.serial.call("INFO", wait=5, idle=3, attempts=1)
        if "BOUNDED=1" not in info:
            raise RuntimeError(f"updated agent is not bounded: {info}")
        version = re.search(r"VERSION=([^\s]+)", info)
        return {
            "local": str(local),
            "sha256": want,
            "previous": current,
            "response": response,
            "banner": banner,
            "version": version.group(1) if version else None,
            "info": info,
            "target": target,
            "staged_over": staged_over,
        }

    def _discover_agent_path(self, info: str) -> str:
        """Find the agent script the guest is actually running.

        The UPDATE verb refuses any candidate that is not exactly
        "$PSCommandPath.next", so guessing this wrong does not corrupt
        anything -- it just makes every update fail with a confusing error.
        Agents predating PATH= in their INFO reply do not say where they
        live, and the deployed path is not always the repository default.
        """
        match = re.search(r"(?:^|\s)PATH=(\S+)", info)
        if match:
            return match.group(1)
        if self._ssh_ready():
            try:
                reply = self.ssh.powershell(
                    "(Get-CimInstance Win32_Process -Filter "
                    "\"Name='powershell.exe'\" | Where-Object "
                    "{ $_.CommandLine -match 'agent\\.ps1' -and "
                    "$_.CommandLine -notmatch '\\.next' } | "
                    "Select-Object -First 1).CommandLine",
                    timeout=60,
                )
                found = re.search(
                    r"-File\s+\"?([A-Za-z]:\\[^\"\r\n]*agent\.ps1)", reply
                )
                if found:
                    return found.group(1).strip()
            except (SshUnavailable, OSError):
                pass
        return r"C:\AuroraSilicon\serial\aurora-agent.ps1"

    def _stage_agent(self, local: Path, candidate: str) -> str:
        """Put the replacement agent on the guest, preferring SSH.

        The serial PUT path chunks a 24 kB script across the vUART and has
        deadlocked mid-transfer; scp moves the same file in one shot and
        verifies it. Validation and promotion are unchanged either way: the
        guest still parses and hashes the candidate before it is promoted.
        """
        if self._ssh_ready():
            try:
                self.ssh.push(local, candidate)
                return "ssh"
            except SshUnavailable:
                # Only a dropped link falls back. A hash mismatch is a real
                # failure and must surface rather than be retried elsewhere.
                self.ssh.invalidate()
        self.serial.push(local, candidate)
        return "serial"

    def _bootstrap_agent_update(self, target: str, candidate: str, want: str) -> str:
        """One-time migration for agents predating the UPDATE wire verb."""
        banner = self.serial.agent_ready[1] if self.serial.agent_ready else ""
        match = re.search(r"\bpid=(\d+)\b", banner, re.IGNORECASE)
        if match is None:
            raise RuntimeError("cannot bootstrap update: agent READY banner has no pid")
        agent_pid = int(match.group(1))
        target_q = self.serial._ps_quote(target)
        candidate_q = self.serial._ps_quote(candidate)
        previous_q = self.serial._ps_quote(target + ".previous")
        # The detached helper only supplies a grace period for the successful
        # response to drain. Readiness synchronization remains event-driven.
        script = (
            f"$want='{want}'; $next={candidate_q}; $target={target_q}; "
            "$tokens=$null; $errors=$null; "
            "[void][Management.Automation.Language.Parser]::ParseFile($next,[ref]$tokens,[ref]$errors); "
            "if($errors.Count){throw (($errors|% Message)-join '; ')}; "
            "$got=(Get-FileHash -LiteralPath $next -Algorithm SHA256).Hash.ToLowerInvariant(); "
            "if($got -ne $want){throw \"candidate hash mismatch: $got\"}; "
            f"Copy-Item -LiteralPath $target -Destination {previous_q} -Force; "
            "Move-Item -LiteralPath $next -Destination $target -Force; "
            "$helper=\"Start-Sleep -Milliseconds 1000; Stop-Process -Id "
            f"{agent_pid} -Force\"; "
            "Start-Process powershell.exe -WindowStyle Hidden -ArgumentList "
            "@('-NoProfile','-Command',$helper) | Out-Null; "
            "\"PROMOTED SHA256=$got; supervisor restart scheduled\""
        )
        return self.serial.call("PS", script, wait=60, idle=30, attempts=1)

    def shutdown(self) -> dict:
        # `/s` is the non-hybrid path unless `/hybrid` is explicitly supplied.
        # There is no `/full` switch for shutdown.exe on this Windows image.
        output = self.serial.call(
            "RUN", "shutdown.exe /s /f /t 0", wait=60, idle=15
        )
        match = re.search(r"(?m)^EXIT=(-?\d+)\s*$", output)
        if match is None:
            raise RuntimeError(
                "Windows shutdown response did not contain an exit status; "
                f"shutdown is unconfirmed: {output.strip()!r}"
            )
        if int(match.group(1)) != 0:
            raise RuntimeError(
                "Windows rejected the shutdown request "
                f"(exit {match.group(1)}): {output.strip()}"
            )
        return {"requested": "full-shutdown", "output": output, "requested_at": time.time()}

    @staticmethod
    def _validate_paths(local: Path, remote: str, *, source: str) -> Path:
        if not PureWindowsPath(remote).is_absolute():
            raise ValueError("remote path must be an absolute Windows path")
        local = local.expanduser().resolve(strict=source == "host")
        if source == "host" and not local.is_file():
            raise ValueError(f"not a regular file: {local}")
        if source == "guest" and local.exists():
            raise FileExistsError(f"refusing to overwrite local evidence: {local}")
        return local

    def _paused_call(self, scope: str, method: str, args, kwargs=None, *, timeout=300) -> dict:
        status = self.hv.status()
        if status.get("state") != "running":
            raise RuntimeError(
                f"guest is already {status.get('state')} ({status.get('reason')}); "
                "a transfer will not resume a pre-existing diagnostic pause"
            )
        primary = None
        try:
            return self.hv.call(scope, method, args, kwargs or {}, timeout=timeout)
        except Exception as exc:
            primary = exc
            raise
        finally:
            try:
                self.hv.continue_guest()
            except Exception:
                if primary is None:
                    raise

    def _proxy_available(self) -> bool:
        try:
            status = self.hv.status()
        except Exception:
            return False
        return "win_push" in (
            status.get("capabilities", {}).get("debug", [])
        )

    def _wait_for_agent(self, timeout=60) -> None:
        # The guest consumes this one request as soon as it resumes. Let the
        # serial waiter's queue provide the wakeup instead of repeatedly
        # replaying PING around guessed sleep intervals.
        try:
            self.serial.call(
                "PING", attempts=1, wait=timeout, idle=timeout,
                acquire_timeout=min(timeout, 5),
            )
        except Exception as exc:
            raise TimeoutError(
                f"Windows agent did not answer after hypervisor resume: {exc}"
            ) from exc

    def push(self, local: Path, remote: str, *, transport="auto") -> dict:
        local = self._validate_paths(local, remote, source="host")
        transport = self._resolve_transport(transport, ("ssh", "proxy", "serial"))
        if transport == "ssh":
            try:
                result = self.ssh.push(local, remote)
            except SshUnavailable:
                self.ssh.invalidate()
                transport = "proxy" if self._proxy_available() else "serial"
                result = (
                    self._push_proxy(local, remote) if transport == "proxy"
                    else self.serial.push(local, remote)
                )
        elif transport == "serial":
            result = self.serial.push(local, remote)
        elif transport == "proxy":
            result = self._push_proxy(local, remote)
        else:
            raise ValueError("push transport must be auto, ssh, proxy, or serial")
        return dict(result, transport=transport)

    def pull(self, remote: str, local: Path, *, transport="auto") -> dict:
        local = self._validate_paths(local, remote, source="guest")
        transport = self._resolve_transport(transport, ("ssh", "serial"))
        if transport == "ssh":
            try:
                result = self.ssh.pull(remote, local)
            except SshUnavailable:
                self.ssh.invalidate()
                transport = "serial"
                result = self.serial.pull(remote, local)
        elif transport == "serial":
            result = self.serial.pull(remote, local)
        else:
            raise ValueError("pull transport must be auto, ssh, or serial")
        return dict(result, transport=transport)

    def _push_proxy(self, local: Path, remote: str) -> dict:
        if not self._proxy_available():
            raise RuntimeError(
                "dpush/proxy is unavailable in the active preload; boot with "
                "the current ABG preload or use --transport serial"
            )
        agent_info = self.serial.call("INFO", wait=5, idle=3, attempts=1)
        if not re.search(r"(?:^|\s)BOUNDED=1(?:\s|$)", agent_info):
            raise RuntimeError(
                "proxy push requires the bounded Aurora guest agent; the "
                "active agent cannot safely recover a stuck save. Upgrade it "
                "with 'abg windows push --transport serial' first"
            )
        raw_size = local.stat().st_size
        want = hashlib.sha256(local.read_bytes()).hexdigest()
        reply = self.serial.call(
            "PSL", f"& {self.serial._ps_quote(LEGACY_XRECV)} alloc {raw_size} 2>&1 | Out-String",
            wait=300, idle=300,
        )
        match = re.search(r"VA=([0-9a-fA-F]+)\s+PID=(\d+)", reply)
        if not match:
            raise RuntimeError(f"guest did not report a pinned buffer: {reply.strip()!r}")
        va, pid = int(match.group(1), 16), int(match.group(2))
        started = time.monotonic()
        written = self._paused_call(
            "debug", "win_push", [va, raw_size, str(local), pid], timeout=300,
        )
        if written.get("value") != raw_size:
            raise IOError(
                f"proxy write refused or was short: expected {raw_size}, got {written.get('value')}; "
                f"hypervisor output: {written.get('output', '').strip()}"
            )
        self._wait_for_agent()
        try:
            saved = self.serial.call(
                "PSL",
                f"& {self.serial._ps_quote(LEGACY_XRECV)} save {va:x} {raw_size} {self.serial._ps_quote(remote)}",
                wait=300, idle=300,
            )
        except AgentRequestTimeout as exc:
            if not exc.acknowledged:
                raise
            # The guest is single-threaded and may have committed the file
            # even when its final response crossed our deadline. Never replay
            # the save. Join the late-completion recovery, then verify the
            # committed file independently before reporting success.
            match = re.search(r"serial request (\d+)", str(exc))
            if match is None or not self.serial.wait_for_recovery(
                int(match.group(1)), 120
            ):
                raise
            verified = self.serial.call(
                "PSL",
                f"$f=Get-Item -LiteralPath {self.serial._ps_quote(remote)} -ea Stop; "
                f"$h=(Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash; "
                "'SAVED verified {0} {1}' -f $f.Length,$h",
                wait=300, idle=300,
            )
            saved = verified
        match = re.search(r"SAVED\s+.+?\s+(\d+)\s+([0-9a-fA-F]{64})\s*$", saved, re.MULTILINE)
        if not match:
            raise RuntimeError(f"guest did not save the pinned buffer: {saved.strip()!r}")
        got_size, got_hash = int(match.group(1)), match.group(2).lower()
        if got_size != raw_size or got_hash != want:
            raise IOError(f"guest verification mismatch: expected {raw_size}/{want}, got {got_size}/{got_hash}")
        return {
            "local": str(local), "remote": remote, "bytes": raw_size,
            "sha256": want, "seconds": time.monotonic() - started,
        }

    def kd_decode(self, path: Path | None = None) -> dict:
        if path is None:
            current = self.serial.kd_status().get("capture")
            if not current:
                raise ValueError("no active KD capture; pass an explicit capture path")
            path = Path(current)
        path = path.expanduser().resolve(strict=True)
        tool = self.serial.config.drivers / "tools" / "win-kd.py"
        completed = subprocess.run(
            [str(self.serial.config.python), str(tool), "decode", str(path)],
            check=False, capture_output=True, text=True,
        )
        if completed.returncode:
            raise RuntimeError(completed.stdout + completed.stderr)
        return {"capture": str(path), "output": completed.stdout, "stderr": completed.stderr}
