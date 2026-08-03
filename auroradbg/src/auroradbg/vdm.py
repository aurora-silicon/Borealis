from __future__ import annotations

import errno
import socket
import struct
from pathlib import Path

from .errors import NotConnectedError

MAGIC = 0x56444D31
MAX_OUTPUT = 1024 * 1024
ALLOWED = {"nop", "reboot"}
class VdmClient:
    """Client for auroradbg's fixed-command privileged macvdmtool helper."""
    def __init__(self, socket_path: Path):
        self.socket_path = socket_path

    def _active_socket(self) -> tuple[Path, str]:
        if self.socket_path.exists():
            return self.socket_path, "integrated"
        raise NotConnectedError("ABG VDM recovery helper is not installed")

    def request(self, command: str) -> dict:
        if command not in ALLOWED:
            raise ValueError(f"VDM command is not allowed: {command!r}")
        path, backend = self._active_socket()
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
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
            header = self._read_exact(sock, 12)
            magic, status, size = struct.unpack("!III", header)
            if magic != MAGIC or size > MAX_OUTPUT:
                raise IOError("invalid VDM helper response")
            output = self._read_exact(sock, size).decode("utf-8", "replace")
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
    def _read_exact(sock: socket.socket, size: int) -> bytes:
        result = bytearray()
        while len(result) < size:
            chunk = sock.recv(size - len(result))
            if not chunk:
                raise EOFError("incomplete VDM helper response")
            result.extend(chunk)
        return bytes(result)

    def status(self) -> dict:
        # Status is deliberately filesystem-only. `nop` talks to macvdmtool
        # and must remain an explicit operator action.
        active = self.socket_path
        backend = "integrated" if active.exists() else None
        return {
            "installed": backend is not None,
            "socket": str(active),
            "backend": backend,
            "integrated_socket": str(self.socket_path),
        }
