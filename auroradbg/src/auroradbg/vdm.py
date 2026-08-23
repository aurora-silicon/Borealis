# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import errno
import socket
import struct
import subprocess
import time
from pathlib import Path

from .errors import NotConnectedError

MAGIC = 0x56444D31
MAX_OUTPUT = 1024 * 1024
# ``recover-reboot`` is still a normal target reboot.  The dedicated native
# implementation may reset the *local* HPM controller once when it inherits a
# wedged DBMa session; it cannot select serial, debug-USB, DFU, or Recovery.
ALLOWED = {"nop", "reboot", "recover-reboot"}
REQUEST_TIMEOUT_SECONDS = 5.0
LEGACY_SOCKET = Path("/var/run/vdmservice.sock")
LEGACY_CLIENT = Path("/usr/local/bin/vdmctl")


class VdmClient:
    """Client for auroradbg's fixed-command privileged macvdmtool helper."""
    def __init__(
        self,
        socket_path: Path,
        *,
        legacy_socket: Path = LEGACY_SOCKET,
        legacy_client: Path = LEGACY_CLIENT,
        request_timeout: float = REQUEST_TIMEOUT_SECONDS,
    ):
        self.socket_path = socket_path
        self.legacy_socket = legacy_socket
        self.legacy_client = legacy_client
        self.request_timeout = request_timeout

    def _active_socket(self) -> tuple[Path, str]:
        if self.socket_path.exists():
            return self.socket_path, "integrated"
        if self.legacy_socket.exists() and self.legacy_client.is_file():
            return self.legacy_socket, "legacy-migration"
        raise NotConnectedError("ABG VDM recovery helper is not installed")

    def request(self, command: str) -> dict:
        if command not in ALLOWED:
            raise ValueError(f"VDM command is not allowed: {command!r}")
        path, backend = self._active_socket()
        if backend == "legacy-migration":
            completed = subprocess.run(
                [str(self.legacy_client), command],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=self.request_timeout,
                check=False,
            )
            if completed.returncode:
                detail = completed.stdout.strip() or "no diagnostic output"
                raise RuntimeError(
                    f"VDM normal reboot service exited with status "
                    f"{completed.returncode}: {detail}"
                )
            return {
                "command": command,
                "status": completed.returncode,
                "output": completed.stdout,
                "socket": str(path),
                "backend": backend,
            }
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            # The privileged helper is a boot-recovery dependency.  A wedged
            # launchd child must not make the daemon's boot RPC wait forever.
            # Keep every IPC wait to one bounded poll slice; the service owns
            # any higher-level retry policy.
            sock.settimeout(self.request_timeout)
            deadline = time.monotonic() + self.request_timeout
            sock.connect(str(path))
            sock.sendall(command.encode("ascii") + b"\n")
            try:
                sock.shutdown(socket.SHUT_WR)
            except OSError as exc:
                # A fast helper may consume the newline-delimited request,
                # send its complete reply, and close before this half-close.
                # The reply remains readable from the socket buffer.
                if exc.errno not in (errno.ENOTCONN, errno.EPIPE):
                    raise
            header = self._read_exact(sock, 12, deadline)
            magic, status, size = struct.unpack("!III", header)
            if magic != MAGIC or size > MAX_OUTPUT:
                raise IOError("invalid VDM helper response")
            output = self._read_exact(
                sock, size, deadline
            ).decode("utf-8", "replace")
        finally:
            sock.close()
        if status:
            detail = output.strip() or "no diagnostic output"
            raise RuntimeError(f"macvdmtool exited with status {status}: {detail}")
        return {
            "command": command,
            "status": status,
            "output": output,
            "socket": str(path),
            "backend": backend,
        }

    @staticmethod
    def _read_exact(
        sock: socket.socket, size: int, deadline: float | None = None,
    ) -> bytes:
        result = bytearray()
        while len(result) < size:
            if deadline is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("VDM helper reply timed out")
                sock.settimeout(remaining)
            chunk = sock.recv(size - len(result))
            if not chunk:
                raise EOFError("incomplete VDM helper response")
            result.extend(chunk)
        return bytes(result)

    def status(self) -> dict:
        # Status is deliberately filesystem-only. `nop` talks to macvdmtool
        # and must remain an explicit operator action.
        if self.socket_path.exists():
            active = self.socket_path
            backend = "integrated"
        elif self.legacy_socket.exists() and self.legacy_client.is_file():
            active = self.legacy_socket
            backend = "legacy-migration"
        else:
            active = self.socket_path
            backend = None
        return {
            "installed": backend is not None,
            "socket": str(active),
            "backend": backend,
            "integrated_socket": str(self.socket_path),
        }
