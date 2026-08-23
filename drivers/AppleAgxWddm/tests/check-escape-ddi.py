#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Structural gate for the two Vulkan property escapes."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ESCAPE = (ROOT / "km" / "AppleAgxWddmEscape.c").read_text()
HARDWARE = (ROOT / "km" / "AppleAgxWddmHardware.c").read_text()
BUILD = (ROOT / "build-macos.sh").read_text()

checks = {
    "escape does not probe dxgkrnl's kernel-addressed DDI buffer":
        "ProbeForWrite(" not in ESCAPE,
    "escape dispatches from the validated header snapshot":
        "switch (local.op)" in ESCAPE,
    "escape copies only the dxgkrnl-marshalled buffer without an unwind handler":
        "RtlCopyMemory(&local, header, sizeof(local));" in ESCAPE and
        "__except (EXCEPTION_EXECUTE_HANDLER)" not in ESCAPE,
    "GET_PARAMS reads measured adapter state":
        "&Adapter->MeasuredParams" in ESCAPE,
    "GET_PARAMS refuses unmeasured topology":
        "!Adapter->MeasuredParamsValid" in ESCAPE,
    "GET_TIME reads the architectural physical counter":
        "_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0)" in ESCAPE,
    "GET_TIME uses the portable exact conversion":
        "ntasi_agx_t6020_ticks_to_ns" in ESCAPE,
    "hardware reads the T6020 identity block":
        "AGXW_SGX_CORE_MASKS_G14X" in HARDWARE,
    "hardware uses the shared measured-params producer":
        "agxkmd_t6020_params_measured" in HARDWARE,
    "power acquisition measures before publication":
        HARDWARE.index("AgxwMeasureGpuParams(adapter)") <
        HARDWARE.index("adapter->PowerDomainsAcquired = TRUE;\n    return 0;"),
    "kernel build links the params producer":
        "agxkmd_t6020_params.c" in BUILD,
    "kernel build links the time producer":
        "agx_time.c" in BUILD,
}

failed = [name for name, ok in checks.items() if not ok]
if failed:
    for name in failed:
        print(f"FAIL: {name}")
    raise SystemExit(1)

print(f"escape-ddi: OK ({len(checks)} checks)")
