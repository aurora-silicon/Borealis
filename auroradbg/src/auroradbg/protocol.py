# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import json
import socket
import uuid
from dataclasses import dataclass
from typing import Any, BinaryIO

MAX_FRAME = 16 * 1024 * 1024


def encode_frame(value: dict[str, Any]) -> bytes:
    return json.dumps(value, separators=(",", ":"), ensure_ascii=False).encode("utf-8") + b"\n"


def read_frame(stream: BinaryIO) -> dict[str, Any]:
    line = stream.readline(MAX_FRAME + 1)
    if not line:
        raise EOFError("connection closed")
    if len(line) > MAX_FRAME or not line.endswith(b"\n"):
        raise ValueError("invalid or oversized RPC frame")
    value = json.loads(line)
    if not isinstance(value, dict):
        raise ValueError("RPC frame must be an object")
    return value


@dataclass(slots=True)
class Request:
    method: str
    params: dict[str, Any]
    id: str

    @classmethod
    def create(cls, method: str, params: dict[str, Any] | None = None) -> "Request":
        return cls(method=method, params=params or {}, id=str(uuid.uuid4()))

    def wire(self) -> dict[str, Any]:
        return {"jsonrpc": "2.0", "id": self.id, "method": self.method, "params": self.params}


def recv_one(sock: socket.socket) -> dict[str, Any]:
    with sock.makefile("rb", buffering=0) as stream:
        return read_frame(stream)
