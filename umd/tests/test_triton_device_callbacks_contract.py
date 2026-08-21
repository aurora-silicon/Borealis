#!/usr/bin/env python3
"""Pin typed device callbacks that must never collapse into the void stub."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "vendor" / "triton" / "tritonDDI.c").read_text(
    encoding="utf-8-sig"
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"triton-device-callbacks: FAIL: {message}")


for tier, fill in (
    ("D3D11", "tritonFillD3D11DeviceFuncs"),
    ("D3D11_1", "tritonFillD3D11_1DeviceFuncs"),
    ("WDDM1_3", "tritonFillWDDM1_3DeviceFuncs"),
    ("WDDM2_0", "tritonFillWDDM2_0DeviceFuncs"),
    ("WDDM2_1", "tritonFillWDDM2_1DeviceFuncs"),
):
    name = f"tritonRelocate{tier}"
    require(name in SOURCE, f"{tier} has no typed relocation callback")
    body_start = SOURCE.rindex(f"static void APIENTRY {name}(")
    body_end = SOURCE.index("\n}\n", body_start)
    body = SOURCE[body_start:body_end]
    require(fill in body and "pfnDestroyDevice = tritonDestroyDevice" in body,
            f"{tier} relocation does not republish its complete live table")

for stage in ("Ps", "Vs", "Gs", "Hs", "Ds", "Cs"):
    require(f"p->pfn{stage}SetShaderWithIfaces" in SOURCE and
            f"triton{stage}SetShaderWithIfaces" in SOURCE,
            f"{stage} interface shader bind still uses a generic stub")

require("if (NumClassInstances == 0u)" in SOURCE,
        "zero-class interface shader bind is not reduced to ordinary bind")
require("tritonSetError(pD, E_NOTIMPL);" in SOURCE,
        "unsupported class instances fail silently")
require("DDI UNIMPLEMENTED: ResourceConvert" in SOURCE and
        "DDI UNIMPLEMENTED: ResourceConvertRegion" in SOURCE,
        "resource conversion callbacks remain anonymous")

print("triton-device-callbacks: PASS")
