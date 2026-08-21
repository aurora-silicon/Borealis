#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin dxgkrnl's NULL-private system-process context lifetime."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
PROCESS = (ROOT / "km" / "AppleAgxWddmProcess.c").read_text(encoding="utf-8")
DEVICE = (ROOT / "km" / "AppleAgxWddmDevice.c").read_text(encoding="utf-8")
CONTEXT = (ROOT / "km" / "AppleAgxWddmContext.c").read_text(encoding="utf-8")
RENDER = (ROOT / "km" / "AppleAgxWddmRender.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"internal-context-ddi: FAIL: {message}")


require("BOOLEAN SystemProcessOwner;" in HEADER and
        "BOOLEAN GdiDevice;" in HEADER and
        "ULONG InternalContextCount;" in HEADER and
        "BOOLEAN InternalContext;" in HEADER,
        "internal context ownership fields are incomplete")
require("*SystemProcessOwner = (process->Flags & 0x1u) != 0u" in PROCESS and
        "&device->SystemProcessOwner" in DEVICE,
        "CreateDevice does not capture validated system-process ownership")
require("pCreateDevice->hDevice == NULL" not in DEVICE,
        "CreateDevice rejects dxgkrnl's NULL scheduler runtime handle")
require("? pCreateDevice->hDevice" in DEVICE and ": (HANDLE)device;" in DEVICE,
        "CreateDevice lacks a durable fallback cookie for NULL hDevice")
require("(pCreateDevice->Flags.Value & ~0x3u)" in DEVICE and
        "device->GdiDevice = pCreateDevice->Flags.GdiDevice" in DEVICE,
        "CreateDevice rejects or loses dxgkrnl's display-topology GdiDevice")
require("device->SystemContextCount != 0u ||" in DEVICE and
        "device->InternalContextCount != 0u" in DEVICE,
        "DestroyDevice can free a live internal context")

# The NULL-private kernel context is admitted on any non-system device: the
# UpdateGpuVA paging companion (see D3DKMTUpdateGpuVirtualAddress remarks)
# arrives on app-owned devices, where SystemProcessOwner is FALSE.  Refusing
# it silently parks VidMm's deferred VA update and strands the caller's
# monitored-fence interlock.
internal = CONTEXT[CONTEXT.index(
    "if (!device->SystemDevice &&"):
    CONTEXT.index(
        "if (device->SystemDevice || pCreateContext->pPrivateDriverData == NULL)")]
for predicate in (
    "pCreateContext->Flags.Value == 0u ||",
    "AGXW_CONTEXT_SYNCHRONIZATION_ONLY_FLAG",
    "device->GdiDevice && pCreateContext->Flags.GdiContext",
    "~AGXW_CONTEXT_GDI_ALLOWED_FLAGS",
    "pCreateContext->NodeOrdinal == AGXW_NODE_3D",
    "pCreateContext->EngineAffinity == 1u",
    "pCreateContext->pPrivateDriverData == NULL",
    "pCreateContext->PrivateDriverDataSize == 0u",
):
    require(predicate in internal,
            f"internal context admission omits {predicate}")
require("context->InternalContext = TRUE;" in internal and
        "device->InternalContextCount++;" in internal and
        "AgxwFillLightweightContextInfo" in internal,
        "internal context is not independently published")
require("SynchronizationOnly is a dxgkrnl-owned queue" in CONTEXT and
        "AGXW_CONTEXT_SYNCHRONIZATION_ONLY_FLAG (1u << 3)" in CONTEXT,
        "empty-submit synchronization contexts are not lightweight")
require("DXGK_ALLOCATION_LIST_SIZE_GDICONTEXT" in internal and
        "pCreateContext->Flags.GdiContext" in internal,
        "GDI context does not publish the required 256-entry allocation list")
require("AGXW_CONTEXT_VIRTUAL_ADDRESSING_FLAG (1u << 2)" in CONTEXT and
        "AGXW_CONTEXT_GDI_ALLOWED_FLAGS" in CONTEXT,
        "GDI context does not admit WDDM2 virtual addressing")
require("pCreateContext->Flags.GdiContext" in internal and
        "AGXW_APERTURE_SEGMENT_SET" in internal,
        "GDI context leaves dxgmms2's DMA pool without a VidMm allocation")
gdi_info = internal[internal.index("if (pCreateContext->Flags.GdiContext)"):
                    internal.index("pCreateContext->hContext = context;")]
require("pCreateContext->Flags.VirtualAddressing" not in gdi_info and
        "ContextInfo.DmaBufferSegmentSet =\n                AGXW_APERTURE_SEGMENT_SET;" in gdi_info,
        "GDI DMA segment selection is still conditional on VirtualAddressing")
require("ContextInfo.DmaBufferSize =\n                (UINT)AGXW_WDDM_LARGE_PAGE_SIZE;" in gdi_info,
        "GDI DMA pool is smaller than the aperture's 64-KiB page contract")
require("ContextInfo->DmaBufferPrivateDataSize = 0u;" in CONTEXT and
        "4-KiB alignment" in CONTEXT,
        "lightweight paging contexts still depend on private packet state")
require("if (context->InternalContext)" in CONTEXT and
        "context->Device->InternalContextCount--;" in CONTEXT,
        "internal context destroy is not paired")
require("BOOLEAN GdiContext;" in HEADER and
        "HANDLE GdiKmdProcess;" in HEADER and
        "ULONG GdiInternalContextCount;" in HEADER and
        "context->GdiContext =" in internal and
        "adapter->GdiKmdProcess = device->KmdProcess;" in internal and
        "adapter->GdiInternalContextCount++;" in internal,
        "GDI context process ownership is not published for paging admission")
internal_destroy = CONTEXT[
    CONTEXT.index("if (context->InternalContext)"):
    CONTEXT.index("if (context->ContextId == 0u")
]
require("if (context->GdiContext)" in internal_destroy and
        "adapter->GdiInternalContextCount--;" in internal_destroy and
        "adapter->GdiKmdProcess = NULL;" in internal_destroy,
        "GDI paging ownership is not withdrawn with the last context")
require("context->SystemContext || context->InternalContext" in CONTEXT and
        RENDER.count("context->InternalContext") >= 2,
        "internal context can escape into VM resolution or render/present")
require("if (device->SystemDevice || pCreateContext->pPrivateDriverData == NULL)" in
        CONTEXT,
        "ordinary user NULL-private contexts are no longer rejected")
require("pCreateContext->hContext == NULL" not in CONTEXT,
        "CreateContext rejects dxgkrnl's NULL scheduler runtime handle")
require(CONTEXT.count(": (HANDLE)context;") == 3,
        "all context families must have a stable NULL-hContext fallback")

destroy_retry = CONTEXT[
    CONTEXT.index("for (attempt = 0u;"):
    CONTEXT.index("if (result != AGXW_CONTEXT_OK)",
                  CONTEXT.index("for (attempt = 0u;"))
]
require("AGXW_CONTEXT_DESTROY_RETRY_LIMIT 250u" in CONTEXT and
        "KeGetCurrentIrql() != PASSIVE_LEVEL" in destroy_retry,
        "user context destroy retry is not bounded at PASSIVE_LEVEL")
for status in (
    "STATUS_DEVICE_BUSY",
    "STATUS_RETRY",
    "STATUS_IO_TIMEOUT",
    "STATUS_INSUFFICIENT_RESOURCES",
):
    require(status in CONTEXT[CONTEXT.index(
                "static BOOLEAN AgxwContextDestroyRetryable"):
                CONTEXT.index("_Use_decl_annotations_\nNTSTATUS AgxwCreateContext")],
            f"context destroy omits retry-safe {status}")
require(destroy_retry.index("AgxwContextUnlock(adapter)") <
        destroy_retry.index("AgxwCompletionDrainApplicationRing(adapter)") <
        destroy_retry.index("KeDelayExecutionThread"),
        "context destroy waits or drains while DeviceLock is held")

print("internal-context-ddi: OK (22 checks)")
