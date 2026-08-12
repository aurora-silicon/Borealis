#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the WDDM callbacks whose public status contract is bugcheck-sensitive.

These callbacks are not ordinary NTSTATUS APIs.  dxgkrnl bugchecks on an
error from the paging SubmitCommand/Patch path or ResetFromTimeout;
SetPowerState and QueryEngineStatus are likewise required to succeed.
RestartFromTimeout is different: it must return the exact retained-epoch
restart result, because SUCCESS permits VidMm to restore purged allocations
and issue paging work immediately. CreateContext accepts only SUCCESS,
NO_MEMORY, or GRAPHICS_DRIVER_MISMATCH. Keep those boundaries explicit.
"""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
CONTEXT = (ROOT / "km" / "AppleAgxWddmContext.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
RENDER = (ROOT / "km" / "AppleAgxWddmRender.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"ddi-status-contract: FAIL: {message}")


def function(source: str, name: str) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", source, re.S)
    require(match is not None, f"missing function {name}")
    start = match.start()
    cursor = match.end() - 1
    depth = 0
    while cursor < len(source):
        if source[cursor] == "{":
            depth += 1
        elif source[cursor] == "}":
            depth -= 1
            if depth == 0:
                return source[start : cursor + 1]
        cursor += 1
    raise SystemExit(f"ddi-status-contract: FAIL: unterminated function {name}")


for callback in ("AgxwPatch", "AgxwSubmitCommand"):
    require(f"AGXW_UNIMPLEMENTED_DDI({callback}" not in DRIVER,
            f"{callback} is still a fatal refusal stub")
    body = function(COMPLETION, callback)
    require("return STATUS_SUCCESS;" in body,
            f"{callback} does not have an unconditional legal success boundary")
    require("STATUS_NOT_IMPLEMENTED" not in body,
            f"{callback} can bugcheck through STATUS_NOT_IMPLEMENTED")

power = function(DRIVER, "AgxwSetPowerState")
require("return STATUS_SUCCESS;" in power and
        "STATUS_NOT_IMPLEMENTED" not in power,
        "SetPowerState is allowed to return failure")

engine = function(DRIVER, "AgxwQueryEngineStatus")
require("EngineStatus.Responsive" in engine and
        "return STATUS_SUCCESS;" in engine and
        "STATUS_NOT_IMPLEMENTED" not in engine,
        "QueryEngineStatus does not always publish a responsive result")

reset = function(DRIVER, "AgxwResetFromTimeout")
require("return STATUS_SUCCESS;" in reset and
        "STATUS_NOT_IMPLEMENTED" not in reset,
        "ResetFromTimeout can return a fatal status")

restart = function(DRIVER, "AgxwRestartFromTimeout")
require("AgxwRestartRetainedGpuEpoch" in restart and
        "return status;" in restart and
        "return STATUS_SUCCESS;" not in restart and
        "STATUS_NOT_IMPLEMENTED" not in restart,
        "RestartFromTimeout masks or refuses the retained restart result")

fence = function(COMPLETION, "AgxwQueryCurrentFence")
require("CurrentFence" in fence and "return STATUS_SUCCESS;" in fence and
        "STATUS_NOT_IMPLEMENTED" not in fence,
        "QueryCurrentFence does not return the adapter's completed fence")

create = function(CONTEXT, "AgxwCreateContext")
returns = set(re.findall(r"\breturn\s+(STATUS_[A-Z0-9_]+)\s*;", create))
allowed = {
    "STATUS_SUCCESS",
    "STATUS_NO_MEMORY",
    "STATUS_GRAPHICS_DRIVER_MISMATCH",
}
require(returns <= allowed,
        f"CreateContext leaks forbidden statuses: {sorted(returns - allowed)}")

render = function(RENDER, "AgxwRender")
render_statuses = set(re.findall(r"\bSTATUS_[A-Z0-9_]+\b", render))
render_allowed = {
    "STATUS_SUCCESS",
    "STATUS_INVALID_PARAMETER",
    "STATUS_INVALID_USER_BUFFER",
    "STATUS_NO_MEMORY",
    "STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER",
}
require(render_statuses <= render_allowed,
        f"Render uses undocumented statuses: {sorted(render_statuses - render_allowed)}")

present = function(RENDER, "AgxwPresent")
present_statuses = set(re.findall(r"\bSTATUS_[A-Z0-9_]+\b", present))
require(present_statuses <= {
            "STATUS_SUCCESS",
            "STATUS_INVALID_PARAMETER",
            "STATUS_GRAPHICS_CANNOTCOLORCONVERT",
        },
        f"Present uses undocumented statuses: {sorted(present_statuses)}")

print("ddi-status-contract: OK")
