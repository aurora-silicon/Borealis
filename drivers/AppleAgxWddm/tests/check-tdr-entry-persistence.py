#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Pin pre-recovery TDR evidence so a failing callback cannot leave stale data."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"tdr-entry-persistence: FAIL: {message}")


def function(source: str, name: str) -> str:
    match = re.search(
        rf"^[A-Za-z_][A-Za-z0-9_\s*]*\b{name}\s*\([^;]*?\)\s*\{{",
        source,
        re.S | re.M,
    )
    require(match is not None, f"missing function {name}")
    cursor = match.end() - 1
    depth = 0
    while cursor < len(source):
        if source[cursor] == "{":
            depth += 1
        elif source[cursor] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : cursor + 1]
        cursor += 1
    raise SystemExit(f"tdr-entry-persistence: FAIL: unterminated {name}")


for token, value in (
    ("AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY", 11),
    ("AGXW_TDR_RECOVERY_STAGE_RESTART_ENTRY", 12),
    ("AGXW_TDR_RECOVERY_STAGE_DEFERRED_OWNERS", 13),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_PREPARE_RTKIT", 14),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_GRAPH", 15),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_REBUILD_QUEUE", 16),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_REPLAY_UAT", 17),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_MAILBOX_PROOF", 18),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_START", 19),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_WAIT_UAT", 20),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_RESTART_FIRMWARE", 21),
    ("AGXW_TDR_RECOVERY_STAGE_ASC_FAIL_STOP", 22),
):
    require(
        re.search(rf"\b{token}\s*=\s*{value}\b", CONTRACT) is not None,
        f"missing stable {token} sentinel",
    )

reset = function(DRIVER, "AgxwResetFromTimeout")
reset_entry = reset.index("AGXW_TDR_RECOVERY_STAGE_RESET_ENTRY")
reset_pending = reset.index("TdrInPlaceRecoveryLastStatus")
reset_first_persist = reset.index("AgxwPersistTdrPagingDiagnostics")
reset_recovery = reset.index("AgxwTryInPlaceTdrRecovery")
reset_final_persist = reset.rindex("AgxwPersistTdrPagingDiagnostics")
require(
    reset_entry < reset_pending < reset_first_persist < reset_recovery
    < reset_final_persist < reset.index("return STATUS_SUCCESS;"),
    "ResetFromTimeout does not persist entry and final evidence around recovery",
)
require(
    "STATUS_PENDING" in reset[reset_pending:reset_first_persist]
    and "KeMemoryBarrier" in reset[reset_pending:reset_first_persist],
    "ResetFromTimeout entry record lacks pending status or publication barrier",
)
require(
    reset.count("AgxwPersistTdrPagingDiagnostics") == 2,
    "ResetFromTimeout must have exactly entry and final persistence points",
)

restart = function(DRIVER, "AgxwRestartFromTimeout")
restart_entry = restart.index("AGXW_TDR_RECOVERY_STAGE_RESTART_ENTRY")
restart_pending = restart.index("TdrRecoveryRestartStatus")
restart_first_persist = restart.index("AgxwPersistTdrPagingDiagnostics")
restart_in_place = restart.index("AgxwRestartInPlaceGpuEpoch")
restart_failstop = restart.rindex("AgxwFinalizeTdrFailStop")
restart_final_status = restart.rindex("TdrRecoveryRestartStatus")
restart_final_persist = restart.rindex("AgxwPersistTdrPagingDiagnostics")
require(
    restart_entry < restart_pending < restart_first_persist < restart_in_place
    < restart_failstop < restart_final_status < restart_final_persist
    < restart.index("return status;"),
    "RestartFromTimeout does not persist entry and final evidence around helpers",
)
require(
    "STATUS_PENDING" in restart[restart_pending:restart_first_persist]
    and "KeMemoryBarrier" in restart[restart_pending:restart_first_persist],
    "RestartFromTimeout entry record lacks pending status or publication barrier",
)
require(
    restart.count("AgxwPersistTdrPagingDiagnostics") == 2,
    "RestartFromTimeout must have exactly entry and final persistence points",
)

print("tdr-entry-persistence: OK")
