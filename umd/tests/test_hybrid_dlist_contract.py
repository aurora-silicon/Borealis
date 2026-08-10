#!/usr/bin/env python3
"""Static contract for the bounded hybrid-discrete dList selector."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "dlist" / "aurora_dlist.c").read_text(encoding="utf-8")
EXPORTS = (ROOT / "dlist" / "AuroraDList.def").read_text(encoding="utf-8")
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")
CAPS = (
    ROOT.parent / "drivers" / "AppleAgxWddm" / "km" / "AppleAgxWddmCaps.c"
).read_text(encoding="utf-8")
INF = (
    ROOT.parent / "drivers" / "AppleAgxWddm" / "AppleAgxWddm.inx"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"hybrid-dlist: FAIL: {message}")


for symbol in ("QueryDListForApplication1", "QueryDListForApplication2"):
    require(symbol in SOURCE, f"{symbol} implementation is absent")
    require(EXPORTS.splitlines().count(f"    {symbol}") == 1,
            f"{symbol} export is absent or duplicated")

require("D3DDDI_DLIST_QUERY_RESULT_HIGH_PERFORMANCE_PREFERENCE" in SOURCE,
        "the dList does not select the hardware GPU")
require("D3DDDI_DLIST_QUERY_DECISION_FACTOR_DLIST_APP_ENTRY" in SOURCE,
        "the dList decision is not attributed to its policy entry")
require("malloc" not in SOURCE and "HeapAlloc" not in SOURCE,
        "the hot dList callback performs an allocation")
require("caps->HybridDiscrete = TRUE;" in CAPS,
        "the KMD does not advertise the discrete hybrid role")
require("caps->HybridIntegrated = FALSE;" in CAPS,
        "the render-only KMD falsely advertises an integrated role")
require("caps->MemoryManagementCaps.CrossAdapterResource = 1;" in CAPS,
        "hybrid selection is not paired with cross-adapter resources")
require("UserModeDListDriverName" in INF and
        "%REG_MULTI_SZ%, AuroraDList.dll" in INF,
        "the dList DLL is not registered by name")
require("UserModeDListDriverNameWow" not in "\n".join(
            line.split(";", 1)[0] for line in INF.splitlines()),
        "the native ARM64 dList is incorrectly registered for WOW")
require("AuroraDList.dll" in BUILD and "204800" in BUILD,
        "the build does not emit and bound the dList DLL")

print("hybrid-dlist: OK (allocation-free high-performance selector)")
