#!/usr/bin/env python3
"""Pin the dxgkrnl-facing WDDM revision contract.

The WDK defaults an undefined DXGKDDI_INTERFACE_VERSION to its newest revision.
That silently changes DRIVER_INITIALIZATION_DATA's layout and Version whenever
the toolchain is updated.  Live target A/B evidence additionally pins the
DXGK_DRIVERCAPS model report to DXGKDDI_WDDMv2 for this 0x5023 table.
"""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"interface-version: FAIL: {message}")


require(
    "#define AGXW_DDI_INTERFACE_VERSION 0x5023" in HEADER,
    "WDDM 2.0 functional interface is not pinned before WDK headers",
)
pin = HEADER.index("#define AGXW_DDI_INTERFACE_VERSION 0x5023")
wdk_include = HEADER.index("#include <dispmprt.h>")
require(pin < wdk_include, "DDI revision pin occurs after dispmprt.h")
require(
    "#define DXGKDDI_INTERFACE_VERSION AGXW_DDI_INTERFACE_VERSION" in HEADER,
    "pinned revision is not supplied to the WDK",
)
require(
    "DXGKDDI_INTERFACE_VERSION_WDDM2_0" in HEADER,
    "compile-time WDDM 2.0 assertion is absent",
)
require(
    "init.Version = DXGKDDI_INTERFACE_VERSION;" in ENTRY,
    "DriverEntry does not register the pinned functional interface",
)
require(
    "caps->WDDMVersion = DXGKDDI_WDDMv2;" in CAPS,
    "DRIVERCAPS does not report the live-proven WDDM 2.0 model",
)
require(
    "caps->WDDMVersion = 0u;" not in CAPS,
    "disproven zero WDDM model report returned",
)
require(
    "#define AGXW_DXGK_PAGESIZE_64KB ((UINT16)4u)" in MEMORY and
    "info->MinimumPageSize = AGXW_DXGK_PAGESIZE_64KB;" in MEMORY and
    "info->RecommendedPageSize = AGXW_DXGK_PAGESIZE_64KB;" in MEMORY,
    "WDDM 2.0 allocation page-size contract is not 64 KiB",
)
require(
    "info->Alignment =" not in MEMORY,
    "legacy byte Alignment corrupts the WDDM 2.0 page-size union",
)

print("interface-version: OK (WDDM 2.0 DDI 0x5023; caps model 0x2000)")
