# Copyright (c) 2026 Aurora Silicon

"""Headless WinDbg/DbgEng sessions backed by one or two QEMU VMs.

The Windows debugger itself stays inside a Windows ARM64 VM.  The host only
does three things:

* launch the debugger VM (and, optionally, a second target VM),
* connect the debugger VM's JSON control port, and
* connect its emulated COM1 to either the physical Windows KD bridge or the
  target VM's Unix socket.

The KD path is deliberately opaque bytes.  It is not a line protocol and must
never pass through ``readline`` or text decoding.
"""

from __future__ import annotations

import json
import os
import queue
import shutil
import socket
import subprocess
import threading
import time
from collections import deque
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable

from .errors import BusyError


class WindbgError(RuntimeError):
    """A debugger session could not be started or controlled."""


def _now() -> float:
    return time.time()


def _short_socket(prefix: str, suffix: str) -> Path:
    """Return a short Unix-socket path (macOS caps QEMU paths at 104 bytes)."""
    return Path("/tmp") / f"{prefix}-{os.getpid()}-{time.time_ns()}{suffix}"


def _require_file(value: str | Path | None, label: str) -> Path:
    if value is None:
        raise ValueError(f"{label} is required")
    path = Path(value).expanduser().resolve()
    if not path.is_file():
        raise FileNotFoundError(f"{label} does not exist: {path}")
    return path


def _default_qemu() -> str:
    candidates = [
        os.environ.get("AURORADBG_QEMU"),
        shutil.which("qemu-system-aarch64"),
        "/opt/homebrew/bin/qemu-system-aarch64",
    ]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return str(Path(candidate).resolve())
    raise FileNotFoundError(
        "qemu-system-aarch64 was not found; pass --qemu /path/to/qemu-system-aarch64"
    )


class QemuProcess:
    """Small, kill-safe owner for one QEMU child and its log."""

    def __init__(self, name: str, argv: list[str], log_path: Path):
        self.name = name
        self.argv = list(argv)
        self.log_path = log_path
        self.process: subprocess.Popen[bytes] | None = None
        self.started_at: float | None = None

    def start(self) -> dict[str, Any]:
        if self.process is not None and self.process.poll() is None:
            return self.status()
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        with self.log_path.open("ab") as log:
            self.process = subprocess.Popen(
                self.argv,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.STDOUT,
                start_new_session=True,
                close_fds=True,
            )
        self.started_at = _now()
        return self.status()

    def stop(self, timeout: float = 8.0) -> dict[str, Any]:
        process = self.process
        if process is None:
            return self.status()
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=timeout)
        return self.status()

    def status(self) -> dict[str, Any]:
        process = self.process
        return {
            "name": self.name,
            "pid": process.pid if process else None,
            "running": bool(process and process.poll() is None),
            "exit_code": process.poll() if process else None,
            "started_at": self.started_at,
            "log": str(self.log_path),
            "argv": self.argv,
        }


class JsonRpcConnection:
    """Persistent line-delimited JSON connection used by the Windows agent."""

    def __init__(self, sock: socket.socket, on_event: Callable[[dict], None] | None = None):
        self.sock = sock
        self.sock.settimeout(None)
        self.file = sock.makefile("rb")
        self.on_event = on_event
        self._send_lock = threading.Lock()
        self._pending_lock = threading.Lock()
        self._pending: dict[int, queue.Queue[dict[str, Any] | BaseException]] = {}
        self._next_id = 1
        self._closed = threading.Event()
        self._reader = threading.Thread(target=self._read_loop, name="windbg-rpc", daemon=True)
        self._reader.start()

    @classmethod
    def connect(
        cls,
        host: str,
        port: int,
        *,
        timeout: float = 5.0,
        on_event: Callable[[dict], None] | None = None,
    ) -> "JsonRpcConnection":
        sock = socket.create_connection((host, port), timeout=timeout)
        return cls(sock, on_event=on_event)

    @classmethod
    def connect_unix(
        cls,
        path: str | Path,
        *,
        timeout: float = 5.0,
        on_event: Callable[[dict], None] | None = None,
    ) -> "JsonRpcConnection":
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.connect(str(path))
        return cls(sock, on_event=on_event)

    def _read_loop(self) -> None:
        error: BaseException = WindbgError("Windows debugger agent disconnected")
        try:
            while True:
                raw = self.file.readline()
                if not raw:
                    break
                try:
                    message = json.loads(raw.decode("utf-8"))
                except (UnicodeDecodeError, json.JSONDecodeError):
                    continue
                if "id" not in message:
                    if self.on_event:
                        self.on_event(message)
                    continue
                with self._pending_lock:
                    waiter = self._pending.get(int(message["id"]))
                if waiter:
                    waiter.put(message)
        except (OSError, ValueError) as exc:
            error = exc
        finally:
            self._closed.set()
            with self._pending_lock:
                waiters = list(self._pending.values())
            for waiter in waiters:
                waiter.put(error)

    def request(self, method: str, params: dict[str, Any] | None = None, *, timeout: float = 30.0) -> Any:
        if self._closed.is_set():
            raise WindbgError("Windows debugger agent is disconnected")
        with self._pending_lock:
            request_id = self._next_id
            self._next_id += 1
            waiter: queue.Queue[dict[str, Any] | BaseException] = queue.Queue(maxsize=1)
            self._pending[request_id] = waiter
        message = {"id": request_id, "method": method, "params": params or {}}
        try:
            with self._send_lock:
                self.sock.sendall((json.dumps(message, separators=(",", ":")) + "\n").encode("utf-8"))
            try:
                response = waiter.get(timeout=timeout)
            except queue.Empty as exc:
                raise TimeoutError(f"windbg agent request {method!r} timed out after {timeout}s") from exc
            if isinstance(response, BaseException):
                raise WindbgError(str(response)) from response
            if not response.get("ok", False):
                raise WindbgError(str(response.get("error", f"windbg agent rejected {method}")))
            return response.get("result")
        finally:
            with self._pending_lock:
                self._pending.pop(request_id, None)

    def close(self) -> None:
        self._closed.set()
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass
        try:
            self.file.close()
        except OSError:
            pass


@dataclass(slots=True)
class WindbgOptions:
    target: str
    debugger_disk: Path
    debugger_firmware: Path
    target_disk: Path | None = None
    target_firmware: Path | None = None
    qemu: str | None = None
    target_qemu: str | None = None
    accel: str = "hvf"
    debugger_memory: str = "4G"
    target_memory: str = "4G"
    debugger_smp: int = 2
    target_smp: int = 2
    kernel_irqchip: str = "auto"
    kd_port: int = 50000
    control_port: int = 50001
    guest_control_port: int = 5959
    control_transport: str = "tcp"
    control_socket: Path | None = None
    target_socket: Path | None = None
    symbols: str | None = None
    agent_timeout: float = 180.0
    qemu_args: tuple[str, ...] = ()


def _accel_args(
    accel: str,
    qemu: str | None = None,
    kernel_irqchip: str = "auto",
) -> list[str]:
    if accel == "hvf":
        if kernel_irqchip not in ("auto", "on", "off"):
            raise ValueError("kernel_irqchip must be auto, on, or off")
        # The patched Asahi QEMU build needs this workaround for Windows on
        # Apple Silicon. Stock QEMU 11 rejects the property entirely, so
        # auto only emits it for the known patched build family.
        use_off = (
            kernel_irqchip == "off"
            or (
                kernel_irqchip == "auto"
                and qemu is not None
                and "qemu-hvf" in str(qemu).lower()
            )
        )
        value = "hvf,kernel-irqchip=off" if use_off else "hvf"
        if kernel_irqchip == "on":
            value = "hvf,kernel-irqchip=on"
        return ["-accel", value, "-cpu", "host"]
    if accel == "tcg":
        return ["-accel", "tcg,thread=multi", "-cpu", "max"]
    raise ValueError("accel must be hvf or tcg")


def _common_qemu_args(
    qemu: str,
    *,
    firmware: Path,
    disk: Path,
    memory: str,
    smp: int,
    serial: str,
    name: str,
    accel: str,
    network: str,
    extra: tuple[str, ...],
    kernel_irqchip: str = "auto",
) -> list[str]:
    serial_id = "AWDBG-T" if "target" in name else "AWDBG-D"
    args = [
        qemu,
        "-name", name,
        "-machine", "virt,gic-version=3",
        *_accel_args(accel, qemu, kernel_irqchip),
        "-smp", str(smp),
        "-m", memory,
        "-bios", str(firmware),
        "-device", "ramfb",
        "-device", "qemu-xhci,id=xhci",
        "-device", "usb-kbd,bus=xhci.0",
        "-device", "usb-tablet,bus=xhci.0",
        "-drive", f"if=none,id=system,format=qcow2,file={disk},discard=unmap",
        "-device", f"nvme,drive=system,serial={serial_id},bootindex=2",
        "-display", "none",
        "-serial", serial,
        "-nic", network,
        *extra,
    ]
    return args


class WindbgManager:
    """Own one debugger VM session and optionally one target QEMU session."""

    def __init__(self, config, serial=None, *, events=None):
        self.config = config
        self.serial = serial
        self.events = events
        self._lock = threading.RLock()
        self._session_dir: Path | None = None
        self._options: WindbgOptions | None = None
        self._debugger: QemuProcess | None = None
        self._target: QemuProcess | None = None
        self._rpc: JsonRpcConnection | None = None
        self._kd_started = False
        self._state = "idle"
        self._error: str | None = None
        self._started_at: float | None = None
        self._last_event: dict[str, Any] | None = None
        self._event_lock = threading.Lock()
        self._event_buffer: deque[dict[str, Any]] = deque(maxlen=2000)

    def _publish(self, kind: str, data: dict[str, Any]) -> None:
        event = {"time": _now(), "kind": kind, "data": data}
        with self._event_lock:
            self._last_event = event
            self._event_buffer.append(event)
        if self.events:
            self.events.publish(kind, data)

    def _on_agent_event(self, event: dict) -> None:
        self._publish("windbg.output", event)

    def _qemu_path(self, explicit: str | None) -> str:
        return str(Path(explicit).expanduser().resolve()) if explicit else _default_qemu()

    def _make_options(self, params: dict[str, Any]) -> WindbgOptions:
        target = str(params.get("target", "mac")).lower()
        if target not in ("mac", "qemu"):
            raise ValueError("windbg target must be mac or qemu")
        debugger_disk = _require_file(params.get("debugger_disk"), "debugger disk")
        debugger_firmware = _require_file(params.get("debugger_firmware"), "debugger firmware")
        target_disk = None
        target_firmware = None
        if target == "qemu":
            target_disk = _require_file(params.get("target_disk"), "target disk")
            if target_disk == debugger_disk:
                raise ValueError("debugger disk and target disk must be different files")
            target_firmware = _require_file(
                params.get("target_firmware") or params.get("debugger_firmware"),
                "target firmware",
            )
        qemu = self._qemu_path(params.get("qemu"))
        target_qemu = self._qemu_path(params.get("target_qemu") or qemu) if target == "qemu" else None
        qemu_args = tuple(str(value) for value in params.get("qemu_args", ()))
        target_socket = (
            Path(params["target_socket"]).expanduser().resolve()
            if params.get("target_socket")
            else _short_socket("aurora-windbg", ".kd")
        )
        control_socket = (
            Path(params["control_socket"]).expanduser().resolve()
            if params.get("control_socket")
            else _short_socket("aurora-windbg", ".control")
        )
        for label, path in (("target KD socket", target_socket), ("control socket", control_socket)):
            if len(str(path)) >= 100:
                raise ValueError(f"{label} is too long for QEMU's Unix socket limit: {path}")
        return WindbgOptions(
            target=target,
            debugger_disk=debugger_disk,
            debugger_firmware=debugger_firmware,
            target_disk=target_disk,
            target_firmware=target_firmware,
            qemu=qemu,
            target_qemu=target_qemu,
            accel=str(params.get("accel", "hvf")),
            debugger_memory=str(params.get("debugger_memory") or params.get("memory") or "4G"),
            target_memory=str(params.get("target_memory") or params.get("memory") or "4G"),
            debugger_smp=int(params.get("debugger_smp") or params.get("smp") or 2),
            target_smp=int(params.get("target_smp") or params.get("smp") or 2),
            kernel_irqchip=str(params.get("kernel_irqchip", "auto")),
            kd_port=int(params.get("kd_port", 50000)),
            control_port=int(params.get("control_port", 50001)),
            guest_control_port=int(params.get("guest_control_port", 5959)),
            control_transport=str(params.get("control_transport", "tcp")),
            control_socket=control_socket,
            target_socket=target_socket,
            symbols=str(params["symbols"]) if params.get("symbols") else None,
            agent_timeout=float(params.get("agent_timeout", 180)),
            qemu_args=qemu_args,
        )

    def start(self, params: dict[str, Any]) -> dict[str, Any]:
        with self._lock:
            if self._state not in ("idle", "stopped", "error"):
                raise BusyError(f"a WinDbg session is already {self._state}")
            options = self._make_options(params)
            session_dir = self.config.state_dir / "windbg" / f"{time.time_ns()}-{os.getpid()}"
            session_dir.mkdir(parents=True, exist_ok=False)
            self._session_dir = session_dir
            self._options = options
            self._state = "starting"
            self._error = None
            self._started_at = _now()
            self._kd_started = False
            self._publish("windbg.starting", {"target": options.target, "session": str(session_dir)})
            try:
                if options.target == "mac":
                    if self.serial is None:
                        raise WindbgError("the Mac target requires the ABG serial manager")
                    self.serial.kd_start("127.0.0.1", options.kd_port)
                    self._kd_started = True
                    serial = (
                        f"socket,id=kd,host=127.0.0.1,port={options.kd_port},"
                        "server=off"
                    )
                else:
                    assert options.target_disk is not None
                    assert options.target_firmware is not None
                    target_socket = options.target_socket
                    if target_socket.exists():
                        raise FileExistsError(
                            f"target KD socket already exists; remove the stale socket or pass --target-socket: {target_socket}"
                        )
                    target_serial = "socket,id=kd,path=" + str(target_socket) + ",server=on,wait=off"
                    target_args = _common_qemu_args(
                        options.target_qemu or options.qemu or _default_qemu(),
                        firmware=options.target_firmware,
                        disk=options.target_disk,
                        memory=options.target_memory,
                        smp=options.target_smp,
                        serial="chardev:kd",
                        name="aurora-kd-target",
                        accel=options.accel,
                        kernel_irqchip=options.kernel_irqchip,
                        network="none",
                        extra=(
                            "-chardev", target_serial,
                        ),
                    )
                    self._target = QemuProcess("target", target_args, session_dir / "target-qemu.log")
                    self._target.start()
                    self._wait_for_path(target_socket, 10)
                    serial = f"socket,id=kd,path={target_socket},server=off"
                if options.control_transport not in ("serial", "tcp"):
                    raise ValueError("control transport must be serial or tcp")
                network = (
                    f"user,model=e1000,hostfwd=tcp:127.0.0.1:{options.control_port}-:{options.guest_control_port}"
                    if options.control_transport == "tcp" else "none"
                )
                debugger_extra = ["-chardev", serial]
                if options.control_transport == "serial":
                    control_serial = (
                        f"socket,id=control,path={options.control_socket},server=on,wait=off"
                    )
                    debugger_extra.extend([
                        "-chardev", control_serial,
                        "-serial", "chardev:control",
                    ])
                debugger_args = _common_qemu_args(
                    options.qemu or _default_qemu(),
                    firmware=options.debugger_firmware,
                    disk=options.debugger_disk,
                    memory=options.debugger_memory,
                    smp=options.debugger_smp,
                    serial="chardev:kd",
                    name="aurora-windbg",
                    accel=options.accel,
                    kernel_irqchip=options.kernel_irqchip,
                    network=network,
                    extra=(*debugger_extra, *options.qemu_args),
                )
                self._debugger = QemuProcess("debugger", debugger_args, session_dir / "debugger-qemu.log")
                self._debugger.start()
                self._rpc = self._connect_agent(options)
                hello = self._rpc.request(
                    "hello", {"protocol": 1},
                    timeout=min(10.0, max(1.0, options.agent_timeout)),
                )
                started = self._rpc.request(
                    "start",
                    {
                        "transport": "serial",
                        "port": "COM1",
                        "baud": 115200,
                        "symbols": options.symbols,
                    },
                    timeout=options.agent_timeout,
                )
                self._state = "ready"
                self._publish("windbg.ready", {"hello": hello, "start": started})
                return self.status()
            except Exception as exc:
                self._state = "error"
                self._error = f"{type(exc).__name__}: {exc}"
                self._publish("windbg.failed", {"error": self._error})
                self._stop_locked()
                raise

    @staticmethod
    def _wait_for_path(path: Path, timeout: float) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if path.exists():
                return
            time.sleep(0.05)
        raise TimeoutError(f"QEMU did not create its KD socket: {path}")

    def _connect_agent(self, options: WindbgOptions) -> JsonRpcConnection:
        deadline = time.monotonic() + options.agent_timeout
        last: Exception | None = None
        while time.monotonic() < deadline:
            try:
                if options.control_transport == "serial":
                    return JsonRpcConnection.connect_unix(
                        options.control_socket, timeout=3, on_event=self._on_agent_event
                    )
                return JsonRpcConnection.connect(
                    "127.0.0.1", options.control_port, timeout=3, on_event=self._on_agent_event
                )
            except (OSError, TimeoutError) as exc:
                last = exc
                if self._debugger and self._debugger.process and self._debugger.process.poll() is not None:
                    raise WindbgError(
                        f"debugger VM exited before its control agent became ready: {self._debugger.status()}"
                    ) from exc
                time.sleep(0.5)
        endpoint = (
            str(options.control_socket)
            if options.control_transport == "serial"
            else f"127.0.0.1:{options.control_port}"
        )
        raise TimeoutError(f"debugger control agent did not listen on {endpoint}: {last}")

    def _stop_locked(self) -> dict[str, Any]:
        rpc, debugger, target, kd_started = self._rpc, self._debugger, self._target, self._kd_started
        self._rpc = None
        self._debugger = None
        self._target = None
        self._kd_started = False
        if rpc:
            try:
                rpc.request("stop", timeout=5)
            except Exception:
                pass
            rpc.close()
        if debugger:
            debugger.stop()
        if target:
            target.stop()
        if kd_started and self.serial:
            try:
                self.serial.kd_stop()
            except Exception:
                pass
        if self._options and self._options.target == "qemu" and self._options.target_socket:
            self._options.target_socket.unlink(missing_ok=True)
        if self._options and self._options.control_transport == "serial" and self._options.control_socket:
            self._options.control_socket.unlink(missing_ok=True)
        self._state = "stopped"
        return self.status()

    def stop(self) -> dict[str, Any]:
        with self._lock:
            if self._state == "idle":
                return self.status()
            result = self._stop_locked()
            self._publish("windbg.stopped", result)
            return result

    def _request(self, method: str, params: dict[str, Any] | None = None, *, timeout: float = 30) -> Any:
        with self._lock:
            if self._state != "ready" or self._rpc is None:
                raise WindbgError(f"WinDbg session is not ready (state={self._state})")
            return self._rpc.request(method, params, timeout=timeout)

    def execute(self, command: str, *, timeout: float = 120) -> Any:
        if not command.strip():
            raise ValueError("WinDbg command cannot be empty")
        result = self._request("exec", {"command": command}, timeout=timeout)
        self._publish("windbg.command", {"command": command})
        return result

    def break_in(self) -> Any:
        return self._request("break", timeout=30)

    def continue_run(self) -> Any:
        return self._request("continue", timeout=30)

    def events_snapshot(self, *, limit: int = 100, wait: float = 0) -> dict[str, Any]:
        if wait:
            time.sleep(min(wait, 30))
        with self._event_lock:
            events = list(self._event_buffer)[-limit:]
        return {"events": events, "latest": events[-1]["time"] if events else None}

    def status(self) -> dict[str, Any]:
        with self._lock:
            options = self._options
            result = {
                "state": self._state,
                "error": self._error,
                "started_at": self._started_at,
                "session": str(self._session_dir) if self._session_dir else None,
                "target": options.target if options else None,
                "control": (
                    (
                        str(options.control_socket)
                        if options.control_transport == "serial"
                        else f"127.0.0.1:{options.control_port}"
                    ) if options else None
                ),
                "agent_connected": bool(self._rpc and not self._rpc._closed.is_set()),
                "kd": (
                    self.serial.kd_status() if self.serial and options and options.target == "mac" else
                    {"socket": str(options.target_socket)} if options else None
                ),
                "debugger_vm": self._debugger.status() if self._debugger else None,
                "target_vm": self._target.status() if self._target else None,
                "last_event": self._last_event,
            }
            return result

    def close(self) -> None:
        self.stop()
