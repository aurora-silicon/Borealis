# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import base64
import dataclasses
import enum
from pathlib import Path
from typing import Any


def jsonable(value: Any, *, depth: int = 0) -> Any:
    """Convert m1n1/Construct values into lossless-enough JSON data."""
    if depth > 12:
        return {"type": type(value).__name__, "repr": repr(value)}
    if value is None or isinstance(value, (bool, int, float, str)):
        return value
    if isinstance(value, bytes):
        return {"type": "bytes", "base64": base64.b64encode(value).decode(), "size": len(value)}
    if isinstance(value, enum.Enum):
        return {"type": type(value).__name__, "name": value.name, "value": value.value}
    if isinstance(value, Path):
        return str(value)
    if dataclasses.is_dataclass(value):
        return jsonable(dataclasses.asdict(value), depth=depth + 1)
    if isinstance(value, dict):
        return {str(key): jsonable(item, depth=depth + 1) for key, item in value.items()}
    if isinstance(value, (list, tuple, set)):
        return [jsonable(item, depth=depth + 1) for item in value]
    if hasattr(value, "items"):
        try:
            return {str(key): jsonable(item, depth=depth + 1) for key, item in value.items()}
        except Exception:
            pass
    return {"type": type(value).__name__, "repr": repr(value)}


def decode_typed(value: Any) -> Any:
    if isinstance(value, dict) and value.get("type") == "bytes" and "base64" in value:
        return base64.b64decode(value["base64"])
    if isinstance(value, list):
        return [decode_typed(item) for item in value]
    if isinstance(value, dict):
        return {key: decode_typed(item) for key, item in value.items()}
    return value
