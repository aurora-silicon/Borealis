# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import inspect
from typing import Any


def method_catalog(scopes: dict[str, Any], *, include_private: bool = False) -> dict[str, list[dict]]:
    catalog: dict[str, list[dict]] = {}
    for scope_name, obj in scopes.items():
        entries = []
        for name in dir(obj):
            if not include_private and name.startswith("_"):
                continue
            try:
                member = getattr(obj, name)
            except Exception:
                continue
            if not callable(member):
                continue
            try:
                signature = str(inspect.signature(member))
            except (TypeError, ValueError):
                signature = "(...)"
            doc = inspect.getdoc(member) or ""
            entries.append({
                "name": name,
                "signature": signature,
                "summary": doc.splitlines()[0] if doc else "",
            })
        catalog[scope_name] = entries
    return catalog


def invoke(scopes: dict[str, Any], scope: str, method: str, args: list, kwargs: dict) -> Any:
    if scope not in scopes:
        raise KeyError(f"unknown scope {scope!r}; choose from {', '.join(sorted(scopes))}")
    obj = scopes[scope]
    if method.startswith("_"):
        raise ValueError("private methods are not remotely callable")
    target = getattr(obj, method, None)
    if not callable(target):
        raise AttributeError(f"{scope}.{method} is not callable")
    return target(*args, **kwargs)
