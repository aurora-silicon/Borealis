#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Pin every WDDM 2 context DMA-pool shape and its allocation policy."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CONTEXT = (ROOT / "km" / "AppleAgxWddmContext.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
RENDER = (ROOT / "km" / "AppleAgxWddmRender.c").read_text(encoding="utf-8")


def section(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"context-info-contract: FAIL: {message}")


lightweight = section(
    CONTEXT,
    "static VOID AgxwFillLightweightContextInfo(",
    "static NTSTATUS AgxwContextStatusToNtStatus",
)
system = section(
    CONTEXT,
    "if (pCreateContext->Flags.SystemContext)",
    "/* Dxgkrnl creates one NULL-private scheduling context",
)
internal = section(
    CONTEXT,
    "if (!device->SystemDevice &&",
    "if (device->SystemDevice || pCreateContext->pPrivateDriverData == NULL)",
)
user_result = section(
    CONTEXT,
    "if (result == AGXW_CONTEXT_OK) {",
    "AgxwContextUnlock(adapter);",
)
template = section(
    QUEUE,
    "RtlZeroMemory(&Adapter->ContextInfoTemplate,",
    "state->Enabled = TRUE;",
)
segment = section(
    CAPS,
    "static NTSTATUS AgxwQuerySegment4",
    "/* ---------------------------------------------------------------------------",
)
allocation = section(
    MEMORY,
    "info->Alignment = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;",
    "pCreateAllocation->hResource = resource;",
)

# RtlZeroMemory is the contract for every field not explicitly made nonzero:
# AllocationListSize, PatchLocationListSize, Reserved, DriverManagesResidency,
# UseIoMmu, Caps.Reserved, and the remaining DXGK_CONTEXTINFO tail.
require(
    lightweight.index("RtlZeroMemory(ContextInfo, sizeof(*ContextInfo));")
    < lightweight.index("ContextInfo->DmaBufferSize"),
    "lightweight output is not fully zero-initialized before publication",
)
require(
    "ContextInfo->DmaBufferSize = (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;"
    in lightweight,
    "lightweight DMA pool does not honor the aperture's 64-KiB page contract",
)
require(
    "ContextInfo->DmaBufferSegmentSet = AGXW_APERTURE_SEGMENT_SET;"
    in lightweight,
    "lightweight DMA pool still selects the legacy segment-zero path",
)
require(
    "ContextInfo->DmaBufferPrivateDataSize = 0u;" in lightweight,
    "lightweight context unexpectedly requires private submit state",
)
require(
    "ContextInfo->Caps.NoPatchingRequired = 1u;" in lightweight,
    "list-free lightweight contexts do not advertise no-patching",
)
require(
    "ContextInfo->PagingCompanionNodeId = AGXW_NODE_3D;" in lightweight,
    "lightweight paging companion node is not the sole node zero",
)
for field in (
    "AllocationListSize",
    "PatchLocationListSize",
    "Reserved",
    "DriverManagesResidency",
    "UseIoMmu",
):
    require(
        f"ContextInfo->{field}" not in lightweight
        and f"ContextInfo->Caps.{field}" not in lightweight,
        f"lightweight zero field {field} is overwritten after zero-init",
    )

require(
    "AgxwFillLightweightContextInfo(&pCreateContext->ContextInfo);" in system,
    "system and UpdateGpuVA paging contexts bypass the hardened helper",
)
require(
    "AgxwFillLightweightContextInfo(&pCreateContext->ContextInfo);" in internal,
    "ordinary kernel context bypasses the hardened helper",
)
gdi = section(
    internal,
    "if (pCreateContext->Flags.GdiContext) {",
    "pCreateContext->hContext = context;",
)
require(
    "DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT" in gdi
    and "AGXW_APERTURE_SEGMENT_SET" in gdi
    and "AGXW_WDDM_LARGE_PAGE_SIZE" in gdi
    and "PatchLocationListSize = 0u;" in gdi
    and "DmaBufferPrivateDataSize =" in gdi
    and "sizeof(AGXW_CDD_DMA_PRIVATE)" in gdi
    and "ContextInfo.Caps.NoPatchingRequired = 1u;" in gdi,
    "GDI context does not retain its exact WDDM2 virtual CDD DMA-pool shape",
)
require(
    "ContextInfo.Caps.Value = 0u;" not in gdi,
    "GDI context still requests a patch list WDDM2 does not provide",
)
require(
    "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK" in user_result
    and "AgxwFillLightweightContextInfo(&context_info);" in user_result,
    "VA-interlock context bypasses the hardened helper",
)
require(
    "RtlCopyMemory(&context_info, &adapter->ContextInfoTemplate," in user_result,
    "ordinary full-user context does not copy the materialized template",
)

for text, description in (
    ("RtlZeroMemory(&Adapter->ContextInfoTemplate,", "full template zero-init"),
    ("AGXW_MAX_CMDBUF_BYTES + (UINT)sizeof(struct agxw_dma_header)",
     "full DMA size"),
    ("AGXW_APERTURE_SEGMENT_SET", "full DMA segment"),
    ("sizeof(struct agxw_submit_private_v4)", "v4 private submit record"),
    ("AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT", "placement-fence vector"),
    ("AllocationListSize = 0u;", "zero full allocation list"),
    ("PatchLocationListSize = 0u;", "zero full patch list"),
    ("Reserved = 0u;", "zero full reserved field"),
    ("Caps.NoPatchingRequired = 1u;", "full no-patching capability"),
    ("Caps.DriverManagesResidency = 0u;", "OS-managed residency"),
    ("Caps.UseIoMmu = 0u;", "GPU-MMU rather than IOMMU"),
    ("Caps.Reserved = 0u;", "zero full capability tail"),
    ("PagingCompanionNodeId = AGXW_NODE_3D;", "full paging companion node"),
):
    require(text in template, f"full-user template omits {description}")

# QuerySegment's paging buffer is separate from the per-context DMA pool. It
# is CPU-written scratch for CPU_VIRTUAL paging and must stay in system memory
# so reset-time paging cannot depend on an aperture mapping.
require(
    "out->PagingBufferSegmentId = 0u;" in segment
    and "out->PagingBufferSize = (UINT)AGXW_PAGE_SIZE;" in segment
    and "out->PagingBufferPrivateDataSize = 0u;" in segment,
    "QuerySegment4 no longer exposes the reset-safe system paging buffer",
)

# This is a GPUVA/GpuMmu render engine: normal allocations are referenced by
# GPU virtual address, while scanout primaries are implicitly physical. Do not
# force every allocation permanently physical merely because memory is UMA.
require(
    "MemoryManagementCaps.VirtualAddressingSupported = 1;" in CAPS
    and "MemoryManagementCaps.GpuMmuSupported = 1;" in CAPS
    and "MemoryManagementCaps.IoMmuSupported = 0;" in CAPS,
    "allocation policy is no longer paired with the GPUVA/GpuMmu caps",
)
require(
    "pRender->AllocationListSize > AGXW_PRESENT_ALLOCATION_LIST_SIZE" in RENDER
    and "pRender->PatchLocationListInSize != 0u" in RENDER,
    "GPUVA render does not bound the advertised present allocation list or reject patches",
)
flag_writes = set(re.findall(r"info->FlagsWddm2\.([A-Za-z0-9_]+)\s*=", allocation))
require(
    flag_writes == {
        "Value", "CpuVisible", "Cached", "FromEndOfSegment",
        "AccessedPhysically", "DisableLargePageMapping",
    },
    "allocation flags gained an unreviewed physical-access policy: "
    + ", ".join(sorted(flag_writes)),
)
require(
    "info->FlagsWddm2.FromEndOfSegment = plan.primary ? 1u : 0u;"
    in allocation,
    "scanout primary can still receive the unretirable zero segment offset",
)
require(
    "info->PreferredSegment.Direction0 = plan.primary ? 1u : 0u;"
    in allocation,
    "preferred-segment direction still overrides the primary's top-down "
    "placement",
)
require(
    "info->FlagsWddm2.AccessedPhysically = plan.primary ? 1u : 0u;"
    in allocation
    and "if (Args->SetAccessedPhysically != 0u)" in MEMORY,
    "physical scanout residency is not isolated to immutable primaries",
)

print("context-info-contract: OK (35 checks)")
