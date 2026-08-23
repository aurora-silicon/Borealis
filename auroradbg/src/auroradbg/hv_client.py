# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import socket
from pathlib import Path

from .errors import NotConnectedError, RpcError
from .protocol import Request, encode_frame, recv_one


class HVClient:
    def __init__(self, socket_path: Path):
        self.socket_path = socket_path

    def request(self, method: str, params: dict | None = None, *, timeout: float = 120) -> dict:
        if not self.socket_path.exists():
            raise NotConnectedError("the active run_guest is not managed by auroradbg")
        request = Request.create(method, params)
        wire = request.wire()
        wire["timeout"] = timeout
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(timeout + 2)
        try:
            sock.connect(str(self.socket_path))
            sock.sendall(encode_frame(wire))
            response = recv_one(sock)
        finally:
            sock.close()
        if response.get("error"):
            error = response["error"]
            raise RpcError(error.get("code", "hv_error"), error.get("message", "HV call failed"), error.get("data"))
        return response.get("result")

    def status(self) -> dict:
        return self.request("status", timeout=3)

    def methods(self) -> dict:
        return self.request("methods")

    def call(self, scope: str, method: str, args=None, kwargs=None, *, timeout=120) -> dict:
        return self.request("call", {
            "scope": scope, "method": method, "args": args or [], "kwargs": kwargs or {},
        }, timeout=timeout)

    def evaluate(self, code: str, *, timeout=120) -> dict:
        return self.request("eval", {"code": code}, timeout=timeout)

    def continue_guest(self) -> dict:
        return self.request("continue")

    def pause_guest(self) -> dict:
        return self.request("pause")

    def exit_guest(self) -> dict:
        return self.request("exit-guest")

    def reboot(self) -> dict:
        return self.request("reboot")
