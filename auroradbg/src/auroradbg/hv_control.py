# Copyright (c) 2026 Aurora Silicon

"""In-process control adapter installed into m1n1's run_guest HV object.

The socket thread never touches proxy APIs. It queues work and requests a
normal m1n1 user interrupt. The hypervisor thread executes every operation
from the paused guest context, preserving m1n1's single-owner invariants.
"""
from __future__ import annotations

import contextlib
import io
import os
import queue
import socket
import threading
import traceback
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .introspection import invoke, method_catalog
from .protocol import encode_frame, read_frame
from .values import decode_typed, jsonable


@dataclass(slots=True)
class _Command:
    request: dict
    done: threading.Event = field(default_factory=threading.Event)
    started: threading.Event = field(default_factory=threading.Event)
    cancelled: threading.Event = field(default_factory=threading.Event)
    state_lock: threading.Lock = field(default_factory=threading.Lock)
    response: dict | None = None


class HVControlAdapter:
    def __init__(self, hv, socket_path: str):
        self.hv = hv
        self.socket_path = Path(socket_path)
        self.queue: queue.Queue[_Command] = queue.Queue()
        self.paused = threading.Event()
        self.reason = "starting"
        self._stop = threading.Event()
        self._original_run_shell = hv.run_shell
        # Instance replacement is intentional: every shell entry, including
        # faults and user interrupts, becomes an RPC-controlled pause.
        hv.run_shell = self.run_shell

    def scopes(self) -> dict[str, Any]:
        scopes = {
            "hv": self.hv,
            "p": self.hv.p,
            "u": self.hv.u,
            "iface": self.hv.iface,
            "fault": _FaultScope(self.hv),
            "debug": _DebugScope(self.hv.shell_locals),
        }
        # XferHostDevice is intentionally exposed as a normal, discoverable
        # scope.  Publishing a file therefore runs on the hypervisor thread,
        # under the same pause as every other proxy operation; the daemon's
        # socket thread never becomes a second proxy owner.
        xfer = getattr(self.hv, "xfer_dev", None)
        if xfer is not None:
            scopes["xfer"] = _XferScope(xfer)
        storage = self.hv.shell_locals.get("auroradbg_storage")
        if storage is not None:
            scopes["storage"] = storage
        return scopes

    def start(self) -> None:
        thread = threading.Thread(target=self._serve, name="auroradbg-hv-control", daemon=True)
        thread.start()

    def _serve(self) -> None:
        if self.socket_path.exists():
            self.socket_path.unlink()
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(str(self.socket_path))
        os.chmod(self.socket_path, 0o600)
        server.listen(8)
        server.settimeout(0.5)
        try:
            while not self._stop.is_set():
                try:
                    conn, _ = server.accept()
                except TimeoutError:
                    continue
                threading.Thread(target=self._client, args=(conn,), daemon=True).start()
        finally:
            server.close()
            self.socket_path.unlink(missing_ok=True)

    def _client(self, conn: socket.socket) -> None:
        with conn:
            try:
                request = read_frame(conn.makefile("rb", buffering=0))
                if request.get("method") == "status":
                    response = self.status(request.get("id"))
                else:
                    command = _Command(request)
                    self.queue.put(command)
                    if not self.paused.is_set():
                        self.hv.interrupt()
                    if not command.done.wait(float(request.get("timeout", 120))):
                        # Timed-out queued work must never execute later.  The
                        # old queue retained it, so a harmless-looking state
                        # command could unexpectedly pause the next boot many
                        # minutes after its caller had given up.
                        with command.state_lock:
                            started = command.started.is_set()
                            if not started:
                                command.cancelled.set()
                        if started:
                            raise TimeoutError(
                                "hypervisor request timed out while running; "
                                "the active operation may still finish, but "
                                "the CLI is no longer waiting"
                            )
                        raise TimeoutError(
                            "hypervisor request timed out in the queue; it was "
                            "cancelled and will not execute later"
                        )
                    response = command.response
            except Exception as exc:
                response = {
                    "jsonrpc": "2.0", "id": None,
                    "error": {"code": type(exc).__name__, "message": str(exc)},
                }
            conn.sendall(encode_frame(response))

    def status(self, request_id=None) -> dict:
        ctx = getattr(self.hv, "ctx", None)
        debug_methods = sorted(
            name for name, value in self.hv.shell_locals.items()
            if name.startswith("win_") and callable(value)
        )
        return {
            "jsonrpc": "2.0", "id": request_id,
            "result": {
                "state": "paused" if self.paused.is_set() else "running",
                "reason": self.reason,
                "cpu": getattr(ctx, "cpu_id", None),
                "exception_reason": str(getattr(self.hv, "exc_reason", "")),
                "exception_code": str(getattr(self.hv, "exc_code", "")),
                "is_fault": self.paused.is_set() and bool(getattr(self.hv, "is_fault", False)),
                "capabilities": {"debug": debug_methods},
                "xfer": {
                    "available": getattr(self.hv, "xfer_dev", None) is not None,
                    "doorbell": getattr(self.hv, "xfer_base", None),
                    "window": getattr(self.hv, "xfer_win", None),
                    "window_size": getattr(self.hv, "xfer_win_size", None),
                    "inbox": str(getattr(getattr(self.hv, "xfer_dev", None), "inbox", "")) or None,
                },
            },
        }

    def run_shell(self, entry_msg="Entering RPC-controlled pause", exit_msg="Continuing"):
        self.reason = entry_msg
        self.paused.set()
        try:
            while True:
                command = self.queue.get()
                with command.state_lock:
                    cancelled = command.cancelled.is_set()
                    if not cancelled:
                        command.started.set()
                if cancelled:
                    command.response = {
                        "jsonrpc": "2.0",
                        "id": command.request.get("id"),
                        "error": {
                            "code": "CancelledError",
                            "message": "request expired before execution",
                        },
                    }
                    command.done.set()
                    continue
                action = command.request.get("method")
                if action == "pause":
                    command.response = {
                        "jsonrpc": "2.0", "id": command.request.get("id"),
                        "result": {"state": "paused", "reason": self.reason},
                    }
                    command.done.set()
                    continue
                if action == "continue":
                    command.response = {"jsonrpc": "2.0", "id": command.request.get("id"), "result": {"state": "running"}}
                    command.done.set()
                    return None
                if action == "exit-guest":
                    from m1n1.proxy import EXC_RET
                    command.response = {"jsonrpc": "2.0", "id": command.request.get("id"), "result": {"state": "exiting"}}
                    command.done.set()
                    return EXC_RET.EXIT_GUEST
                if action == "reboot":
                    command.response = {
                        "jsonrpc": "2.0", "id": command.request.get("id"),
                        "result": {"state": "rebooting"},
                    }
                    command.done.set()
                    # Call the proxy directly. HV.reboot() raises SystemExit
                    # before the socket thread can deliver its acknowledgement.
                    self.hv.p.reboot()
                    raise SystemExit(0)
                command.response = self._execute(command.request)
                command.done.set()
        finally:
            self.paused.clear()
            self.reason = "running"

    def _execute(self, request: dict) -> dict:
        request_id = request.get("id")
        params = decode_typed(request.get("params") or {})
        output = io.StringIO()
        try:
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                if request.get("method") == "methods":
                    value = method_catalog(self.scopes())
                elif request.get("method") == "call":
                    value = invoke(
                        self.scopes(), params["scope"], params["method"],
                        params.get("args", []), params.get("kwargs", {}),
                    )
                elif request.get("method") == "eval":
                    namespace = self.hv.shell_locals
                    code = params["code"]
                    try:
                        compiled = compile(code, "<auroradbg-hv>", "eval")
                    except SyntaxError:
                        exec(compile(code, "<auroradbg-hv>", "exec"), namespace, namespace)
                        value = None
                    else:
                        value = eval(compiled, namespace, namespace)
                else:
                    raise KeyError(f"unknown HV control method {request.get('method')!r}")
            return {
                "jsonrpc": "2.0", "id": request_id,
                "result": {"value": jsonable(value), "output": output.getvalue()},
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0", "id": request_id,
                "error": {
                    "code": type(exc).__name__, "message": str(exc),
                    "data": {"traceback": traceback.format_exc(), "output": output.getvalue()},
                },
            }


class _DebugScope:
    def __init__(self, namespace: dict[str, Any]):
        self._namespace = namespace

    def __dir__(self):
        return sorted(name for name, value in self._namespace.items() if callable(value))

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        value = self._namespace.get(name)
        if not callable(value):
            raise AttributeError(name)
        return value


class _FaultScope:
    """Always-available, symbol-free capture for a paused guest."""

    _BUGCHECK_NAMES = {
        0x7B: "INACCESSIBLE_BOOT_DEVICE",
        0xED: "UNMOUNTABLE_BOOT_VOLUME",
        0x144: "BUGCODE_USB3_DRIVER",
    }

    def __init__(self, hv):
        self._hv = hv

    @staticmethod
    def _integer(value):
        return int(getattr(value, "value", value))

    def snapshot(self):
        ctx = getattr(self._hv, "ctx", None)
        if ctx is None:
            raise RuntimeError("hypervisor has no captured guest context")
        registers = [int(value) for value in ctx.regs]
        result = {
            "cpu": int(ctx.cpu_id),
            "reason": str(getattr(self._hv, "exc_reason", "")),
            "code": str(getattr(self._hv, "exc_code", "")),
            "is_fault": bool(getattr(self._hv, "is_fault", False)),
            "elr": int(ctx.elr),
            "elr_phys": int(ctx.elr_phys or 0),
            "far": int(ctx.far),
            "far_phys": int(ctx.far_phys or 0),
            "spsr": self._integer(ctx.spsr),
            "esr": self._integer(ctx.esr),
            "sp": [int(value) for value in ctx.sp],
            "sp_phys": int(ctx.sp_phys or 0),
            "registers": {f"x{index}": value for index, value in enumerate(registers)},
        }
        # Preserve m1n1's human-readable context and best-effort backtrace in
        # the RPC output while the structured return remains machine-friendly.
        self._hv.context()
        try:
            self._hv.bt()
        except Exception as exc:
            print(f"Stack trace unavailable: {type(exc).__name__}: {exc}")
        return result

    def bugcheck_hint(self):
        snapshot = self.snapshot()
        registers = snapshot["registers"]
        is_reset = registers["x0"] in (0x84000009, 0x84000012)
        code = registers["x21"] if is_reset else 0
        return {
            "classification": "suspected-bugcheck" if code else "not-classified",
            "code": code or None,
            "name": self._BUGCHECK_NAMES.get(code),
            "register": "x21" if code else None,
            "confidence": "suspected" if code else None,
            "provenance": (
                "PSCI SYSTEM_RESET register window; not nt!KiBugCheckData"
                if code else "no PSCI SYSTEM_RESET stop-code hint"
            ),
            "snapshot": snapshot,
        }


class _XferScope:
    """Small management surface around the real XferHostDevice API."""

    def __init__(self, device):
        self._device = device

    def publish_file(self, path, name=None):
        return self._device.publish_file(path, name)

    def publish_dir(self, path, pattern="*"):
        return self._device.publish_dir(path, pattern)

    def unpublish(self, name):
        return self._device.published.pop(name, None) is not None

    def published(self):
        return {name: len(data) for name, data in self._device.published.items()}

    def set_inbox(self, path):
        self._device.set_inbox(path)
        return str(self._device.inbox)

    def stats(self):
        return self._device.stats()


def install(hv, socket_path: str | None = None) -> HVControlAdapter:
    socket_path = socket_path or os.environ["AURORADBG_M1N1_CONTROL_SOCKET"]
    adapter = HVControlAdapter(hv, socket_path)
    adapter.start()
    hv.shell_locals["auroradbg"] = adapter
    return adapter
