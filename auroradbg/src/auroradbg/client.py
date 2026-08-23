# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import os
import socket
import subprocess
import sys
import time

from .config import Config
from .errors import NotConnectedError, RpcError
from .protocol import Request, encode_frame, recv_one

DAEMON_START_TIMEOUT = 10.0
DEFAULT_RPC_TIMEOUT = 30.0


class Client:
    def __init__(self, config: Config, *, autostart=True):
        self.config = config
        self.autostart = autostart

    def _connect(self) -> socket.socket:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(str(self.config.socket))
            return sock
        except OSError:
            sock.close()
        if not self.autostart:
            raise NotConnectedError("auroradbg service is not running")
        self._start_daemon()
        # A retiring daemon retains its process lock until USB owners are
        # fully closed. The successor is already waiting on that lock, so
        # keep probing the control socket without imposing a brittle 8s race.
        deadline = time.monotonic() + DAEMON_START_TIMEOUT
        last = None
        while time.monotonic() < deadline:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                sock.connect(str(self.config.socket))
                return sock
            except OSError as exc:
                last = exc
                sock.close()
                time.sleep(0.05)
        raise NotConnectedError(f"auroradbg service did not start: {last}")

    def _start_daemon(self):
        source = os.path.dirname(os.path.dirname(__file__))
        env = os.environ.copy()
        env["PYTHONPATH"] = source + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
        self.config.state_dir.mkdir(parents=True, exist_ok=True)
        log = open(self.config.state_dir / "daemon.log", "ab", buffering=0)
        subprocess.Popen(
            [sys.executable, "-m", "auroradbg.daemon"], env=env,
            stdin=subprocess.DEVNULL, stdout=log, stderr=log,
            start_new_session=True, close_fds=True,
        )
        log.close()

    def request(self, method: str, params=None, *, timeout=DEFAULT_RPC_TIMEOUT):
        for attempt in range(2):
            try:
                return self._request_once(method, params, timeout=timeout)
            except RpcError as exc:
                if exc.code != "DaemonReloadRequired" or attempt:
                    raise
                self._wait_for_daemon_reload()
        raise AssertionError("unreachable daemon reload retry state")

    def _request_once(
        self, method: str, params=None, *, timeout=DEFAULT_RPC_TIMEOUT,
    ):
        request = Request.create(method, params)
        sock = self._connect()
        sock.settimeout(timeout)
        try:
            sock.sendall(encode_frame(request.wire()))
            response = recv_one(sock)
        finally:
            sock.close()
        if response.get("error"):
            error = response["error"]
            raise RpcError(error.get("code", "rpc_error"), error.get("message", "RPC failed"), error.get("data"))
        return response.get("result")

    def _wait_for_daemon_reload(self, timeout=10.0) -> None:
        deadline = time.monotonic() + timeout
        while self.config.socket.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        if self.config.socket.exists():
            raise NotConnectedError(
                "auroradbg daemon did not release its socket during safe reload"
            )
