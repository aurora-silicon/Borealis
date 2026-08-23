#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the pre-root UpdateGpuVA context to a VM-only WDDM lifetime."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PROJECT = ROOT.parents[1]
contract = (ROOT / "core/agxw_contract.h").read_text(encoding="utf-8")
core = (ROOT / "core/agxw_context.c").read_text(encoding="utf-8")
km = (ROOT / "km/AppleAgxWddmContext.c").read_text(encoding="utf-8")
umd = (
    PROJECT / "gpu/honeykrisp-port/patches/0041-bind-GPUVA-updates-to-WDDM-context.patch"
).read_text(encoding="utf-8")

checks = {
    "shared ABI names the VA interlock flag":
        "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK 0x00000001u" in contract,
    "unknown private flags remain rejected":
        "~AGXW_CONTEXT_PRIVATE_FLAGS_KNOWN" in core,
    "interlock branch exists in portable context core":
        "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u" in core,
    "interlock owns no backend cookie": "slot->backend_cookie = 0u;" in core,
    "interlock owns no materialized queue":
        "slot->backend_materialized = 0u;" in core,
    "interlock still becomes a live generation-safe context":
        "slot->state = AGXW_CONTEXT_SLOT_LIVE;" in core,
    "interlock branch precedes queue creation":
        core.index("AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK) != 0u")
        < core.index("backend->create_queue("),
    "KMD returns lightweight context info":
        "AgxwFillLightweightContextInfo(&context_info);" in km,
    "KMD refuses the interlock as a submit queue":
        "slot.description.private_flags &\n"
        "         AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK" in km,
    "Honeykrisp marks only its UpdateGpuVA context":
        ".flags = AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK" in umd,
}

failed = [name for name, ok in checks.items() if not ok]
if failed:
    raise SystemExit("va-interlock-context: FAIL: " + "; ".join(failed))
print(f"va-interlock-context: OK ({len(checks)} checks)")
