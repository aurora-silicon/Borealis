#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the dxgkrnl-facing WDDM revision contract.

The WDK defaults an undefined DXGKDDI_INTERFACE_VERSION to its newest revision.
That silently changes DRIVER_INITIALIZATION_DATA's layout and Version whenever
the toolchain is updated.

The table is WDDM 2.1 (0x6003).  That revision is not cosmetic: MPO3 --
DxgkDdiCheckMultiPlaneOverlaySupport3 and
DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3, the pair modern dxgkrnl
actually calls -- has no member in DRIVER_INITIALIZATION_DATA below 2.1, so
declaring 2.0 makes multi-plane overlay structurally unreachable no matter what
DXGK_DRIVERCAPS claims.

Declaring 2.1 costs exactly six DDIs, and dxgkrnl refuses to load a table that
is missing any of them (measured at 2.2: CM_PROB_FAILED_ADD / 0xC0000219).
Check all six are registered here, because the failure is a load failure with
no per-DDI diagnostic -- there is nothing to debug from, only this list.

Live target A/B evidence additionally pins the DXGK_DRIVERCAPS model report to
the model matching the table, which is now DXGKDDI_WDDMv2_1.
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
    "#define AGXW_DDI_INTERFACE_VERSION 0x6003" in HEADER,
    "WDDM 2.1 functional interface is not pinned before WDK headers",
)
pin = HEADER.index("#define AGXW_DDI_INTERFACE_VERSION 0x6003")
wdk_include = HEADER.index("#include <dispmprt.h>")
require(pin < wdk_include, "DDI revision pin occurs after dispmprt.h")
require(
    "#define DXGKDDI_INTERFACE_VERSION AGXW_DDI_INTERFACE_VERSION" in HEADER,
    "pinned revision is not supplied to the WDK",
)
require(
    "DXGKDDI_INTERFACE_VERSION_WDDM2_1" in HEADER,
    "compile-time WDDM 2.1 assertion is absent",
)
require(
    "init.Version = DXGKDDI_INTERFACE_VERSION;" in ENTRY,
    "DriverEntry does not register the pinned functional interface",
)
require(
    "caps->WDDMVersion = DXGKDDI_WDDMv2_1;" in CAPS,
    "DRIVERCAPS does not report the WDDM 2.1 model",
)
require(
    "caps->WDDMVersion = 0u;" not in CAPS,
    "disproven zero WDDM model report returned",
)
require(
    "caps->WDDMVersion = DXGKDDI_WDDMv2;" not in CAPS,
    "DRIVERCAPS model report left behind at WDDM 2.0 while the table is 2.1",
)

# The complete 2.1 delta of DRIVER_INITIALIZATION_DATA.  dxgkrnl validates the
# table against the declared revision at DxgkInitialize time and refuses the
# whole driver if an entry it requires is NULL, so a missing registration here
# is a boot-time load failure, not a runtime one.
for ddi in (
    "init.DxgkDdiCheckMultiPlaneOverlaySupport3 =",
    "init.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 =",
    "init.DxgkDdiPostMultiPlaneOverlayPresent =",
    "init.DxgkDdiValidateUpdateAllocationProperty =",
    "init.DxgkDdiControlModeBehavior = ",
    "init.DxgkDdiUpdateMonitorLinkInfo = ",
):
    require(ddi in ENTRY, f"WDDM 2.1 DDI not registered: {ddi.split()[0]}")

# Everything the 2.2 uplift needs is written but guarded, so raising the pin is
# a one-number change.  Losing the guard would register a 2.2-only member into
# a 2.1 table, which does not compile -- but losing the CODE silently returns
# the driver to the state that failed to load at 0x700A.
require(
    "DXGKDDI_INTERFACE_VERSION_WDDM2_2" in ENTRY,
    "staged WDDM 2.2 registration block is gone; the uplift is no longer "
    "a one-number change",
)
require(
    "info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;" in MEMORY,
    "WDDM 2.0 allocation byte-alignment contract is not 64 KiB",
)
require(
    "info->MinimumPageSize" not in MEMORY and
    "info->RecommendedPageSize" not in MEMORY,
    "newer page-size view corrupts the WDDM 2.0 byte Alignment union",
)

print("interface-version: OK (WDDM 2.1 DDI 0x6003; caps model 0x2100; "
      "6/6 2.1 DDIs registered)")
