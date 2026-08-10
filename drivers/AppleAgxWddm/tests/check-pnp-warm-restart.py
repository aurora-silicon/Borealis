#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the StopDevice retained-DMA and next-Start fresh-boot contract."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"pnp-warm-restart: FAIL: {message}")


def function(name: str) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", SOURCE, re.S)
    require(match is not None, f"missing function {name}")
    cursor = match.end() - 1
    depth = 0
    while cursor < len(SOURCE):
        if SOURCE[cursor] == "{":
            depth += 1
        elif SOURCE[cursor] == "}":
            depth -= 1
            if depth == 0:
                return SOURCE[match.start() : cursor + 1]
        cursor += 1
    raise SystemExit(f"pnp-warm-restart: FAIL: unterminated {name}")


require("BOOLEAN PnpRetainedStop;" in HEADER,
        "adapter does not retain the PnP physical-stop phase")

stop = function("AgxwStopGpuDevice")
require("VmTable.live_count" not in stop and
        "ContextTable.live_count" not in stop and
        "ProcessList" not in stop,
        "StopDevice still requires dxgkrnl objects to disappear first")
require("AgxwQuiesceGpuDmaFailStop(adapter)" in stop,
        "StopDevice does not establish the physical no-DMA boundary")
require("adapter->PnpRetainedStop = TRUE" in stop,
        "StopDevice does not publish retained ownership")
require("agxw_hardware_stop" not in stop,
        "StopDevice frees backing before dxgkrnl destroys contexts")
require(stop.index("AgxwQuiesceGpuDmaFailStop(adapter)") <
        stop.index("adapter->PnpRetainedStop = TRUE") <
        stop.index("adapter->Started = FALSE"),
        "retained stop is published before physical stop or after unpublish")

finish = function("AgxwFinalizePnpRetainedStop")
for token in (
    "TdrDmaQuiesced",
    "TdrDeferredAbandon",
    "VmTable.live_count",
    "ContextTable.live_count",
    "UserUat.live_count",
    "agxw_hardware_stop",
    "PnpRetainedStop = FALSE",
):
    require(token in finish, f"retained finalizer omits {token}")
require(finish.index("VmTable.live_count") <
        finish.index("agxw_hardware_stop") <
        finish.index("PnpRetainedStop = FALSE"),
        "old backing is freed before logical-object preflight")

start = function("AgxwStartDevice")
require(start.index("AgxwFinalizePnpRetainedStop(adapter)") <
        start.index("agxw_hardware_start(&adapter->HardwareState"),
        "new firmware starts before the old lifetime is retired")
for poison in (
    "PagingPoisoned",
    "CompletionPoisoned",
    "MailboxPoisoned",
    "TdrDmaQuiesced",
):
    require(f"&adapter->{poison}, 0" in start,
            f"successful fresh boot leaves {poison} latched")

remove = function("AgxwRemoveDevice")
require(remove.index("AgxwStopDevice(adapter)") <
        remove.index("AgxwFinalizePnpRetainedStop(adapter)") <
        remove.index("AgxwDestroyQueueBackend(adapter)") <
        remove.index("AgxwFinalizeDisplayFlip(adapter)"),
        "RemoveDevice frees adapter state before retained hardware teardown")

print("pnp-warm-restart: OK")
