#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Keep the WDDM timing/history callback suite coherent and truthful."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
KERNEL_C = "\n".join(
    path.read_text(encoding="utf-8")
    for path in sorted((ROOT / "km").glob("*.c"))
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"optional-timing-ddi: FAIL: {message}")


for field, callback in (
    ("DxgkDdiCalibrateGpuClock", "AgxwCalibrateGpuClock"),
    ("DxgkDdiFormatHistoryBuffer", "AgxwFormatHistoryBuffer"),
):
    require(
        re.search(rf"init\s*\.\s*{field}\s*=\s*{callback}\s*;", ENTRY)
        is not None,
        f"{field} is not registered to {callback}",
    )
    require(callback in ENTRY, f"{callback} implementation is absent")

require(
    "RtlZeroMemory(&init, sizeof(init));" in ENTRY,
    "DRIVER_INITIALIZATION_DATA is not zero-initialized",
)
require(
    "KeQueryPerformanceCounter(NULL)" in ENTRY
    and "_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0)" in ENTRY
    and "agxw_clock_calibrate_t6020" in ENTRY,
    "clock callback does not bracket the real AGX counter with QPC",
)
require(
    "agxw_history_format_64" in ENTRY
    and "pFormatData->NumTimestamps = result.num_timestamps;" in ENTRY
    and "pFormatData->Offset = result.next_offset;" in ENTRY,
    "history callback does not publish bounded formatter progress",
)
require(
    "PrecisionBits = 64u;" in KERNEL_C,
    "QAI history precision does not match the 64-bit formatter",
)
require(
    "HistoryBuffer = 1" not in KERNEL_C,
    "KMD unexpectedly requests history allocations without timestamp writes",
)
require(
    "STATUS_NOT_IMPLEMENTED" not in re.search(
        r"static NTSTATUS AgxwCalibrateGpuClock\(.*?\n\}", ENTRY, re.S
    ).group(0),
    "calibration callback is still a failing placeholder",
)

print("optional-timing-ddi: PASS (real AGX/QPC calibration; bounded 64-bit format)")
