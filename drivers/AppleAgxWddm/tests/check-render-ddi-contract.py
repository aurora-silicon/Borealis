#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static gate for the pinned WDDM 2.0 full display+render contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ENTRY = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
RENDER = (ROOT / "km" / "AppleAgxWddmRender.c").read_text(encoding="utf-8")
TELEMETRY = (ROOT / "core" / "agxw_startmode.h").read_text(encoding="utf-8")
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"render-ddi-contract: FAIL: {message}")


for field, callback in {
    "DxgkDdiGetStandardAllocationDriverData":
        "AgxwGetStandardAllocationDriverData",
    "DxgkDdiQueryDependentEngineGroup": "AgxwQueryDependentEngineGroup",
    "DxgkDdiSetStablePowerState": "AgxwSetStablePowerState",
    "DxgkDdiControlInterrupt": "AgxwControlInterrupt",
}.items():
    require(
        f"init.{field}" in ENTRY and callback in ENTRY,
        f"{field} is not registered",
    )

require("DXGKQAITYPE_QUERYSEGMENT4" in CAPS, "QUERYSEGMENT4 is absent")
require("DXGKQAITYPE_QUERYSEGMENT3" not in CAPS, "legacy QUERYSEGMENT3 remains")
require("AGXW_PROBE_QAI_QUERYSEGMENT4 = 2" in TELEMETRY,
        "stable telemetry bit does not describe QUERYSEGMENT4")
require("if (out->NbSegment == 0u)" in CAPS,
        "QUERYSEGMENT4 does not use the count-query discriminator")
count_branch = CAPS.index("if (out->NbSegment == 0u)")
stride_read = CAPS.index("suppliedStride = out->SegmentDescriptorStride")
require(count_branch < stride_read,
        "QUERYSEGMENT4 reads undefined count-query output members")
require("suppliedStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)" in CAPS,
        "QUERYSEGMENT4 does not validate the OS stride")
require("seg->Flags.Aperture = 1;" in CAPS, "aperture segment is absent")
require("seg->Flags.CacheCoherent = 0;" in CAPS
        and "mmu->CacheCoherentMemorySupported = 0;" in CAPS
        and "caps->PresentationCaps.NoCacheCoherentApertureMemory = 1;" in CAPS,
        "non-snooping AGX memory is advertised as cache coherent")
require("seg->Flags.CpuVisible" not in CAPS,
        "CpuVisible is meaningless on an aperture segment")
require("seg->Flags.PopulatedFromSystemMemory" not in CAPS,
        "PopulatedFromSystemMemory is invalid on an aperture segment")

require("RtlZeroMemory(caps, Query->OutputDataSize);" in CAPS,
        "DRIVERCAPS does not clear the complete caller-owned output")
require("caps->SchedulingCaps.MultiEngineAware = 1;" in CAPS,
        "context-capable driver is not MultiEngineAware")
require("caps->SchedulingCaps.PreemptionAware = 1;" in CAPS,
        "registered preemption path is not PreemptionAware")
require("caps->FlipCaps.FlipOnVSyncMmIo = TRUE;" in CAPS,
        "WDDM 2.0 render adapter omits required MMIO-vsync flip scheduling")
require("caps->FlipCaps.FlipIndependent = TRUE;" in CAPS,
        "full display adapter omits mandatory independent flip")
require("caps->HybridDiscrete = FALSE;" in CAPS,
        "single display+render adapter is falsely hybrid-discrete")
require("caps->HybridIntegrated = FALSE;" in CAPS,
        "render adapter falsely claims the integrated display role")
require("AGXW_APERTURE_SEGMENT_SIZE UINT64_C(0x40000000)" in CONTRACT,
        "initial VidMm aperture is not the pinned nonzero 1 GiB window")
require("adapter->ApertureSegmentSize =" in ENTRY and
        "(SIZE_T)AGXW_APERTURE_SEGMENT_SIZE" in ENTRY,
        "adapter does not initialize its aperture before capability queries")

require("DXGKQAITYPE_NUMPOWERCOMPONENTS" in CAPS,
        "NUMPOWERCOMPONENTS QAI is absent")
require("*(UINT *)Query->pOutputData = 0u;" in CAPS,
        "runtime power-component count is not zero")
require("DXGKQAITYPE_HISTORYBUFFERPRECISION" in CAPS,
        "HISTORYBUFFERPRECISION QAI is absent")
require("precision[index].PrecisionBits = 64u;" in CAPS,
        "history precision is not 64 bits")
require("case DXGKQAITYPE_PHYSICALADAPTERCAPS:" in CAPS,
        "PHYSICALADAPTERCAPS QAI is absent")
require("AGXW_PROBE_QAI_PHYSICALADAPTERCAPS = 7" in TELEMETRY,
        "physical-adapter caps telemetry bit is not stable")
require("in->PhysicalAdapterIndex != 0u" in CAPS,
        "physical-adapter caps accepts an unknown adapter index")
require("caps->NumExecutionNodes = (WORD)AGXW_NODE_COUNT;" in CAPS and
        "caps->PagingNodeIndex = (WORD)AGXW_NODE_3D;" in CAPS,
        "physical-adapter caps do not report the single-node topology")
require("caps->DxgkPhysicalAdapterHandle = Adapter->DxgkInterface.DeviceHandle;"
        in CAPS,
        "physical-adapter caps do not return dxgkrnl's adapter handle")
require("AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES == 20u" in CAPS,
        "physical-adapter caps do not pin the WDDM 2.0 20-byte wire prefix")
require("Query->OutputDataSize < AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES"
        in CAPS,
        "physical-adapter caps still reject valid buffers by C tail padding")
require("Query->OutputDataSize < sizeof(DXGK_PHYSICALADAPTERCAPS)" not in CAPS,
        "physical-adapter caps still use padded sizeof at the public ABI")
require("caps->Flags.GpuMmuSupported = 1;" in CAPS,
        "physical-adapter caps contradict the GpuMmu path")
require("case DXGKQAITYPE_64BITONLYCAPS:" in CAPS,
        "64BITONLYCAPS QAI is absent")
require("AGXW_PROBE_QAI_64BITONLYCAPS = 8" in TELEMETRY,
        "64-bit-only caps telemetry bit is not stable")
require("sizeof(DXGK_64_BIT_ONLY_CAPS) == sizeof(UINT32)" in CAPS,
        "64-bit-only caps are not pinned to the WDK four-byte ABI")
require("caps->SupportsOnly64Bit = 1;" in CAPS,
        "native ARM64 package does not reject unsupported 32-bit clients")
require("case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:" in CAPS,
        "mandatory WDDM 2.0 display-driver caps query is absent")
require("AgxwQueryDisplayDriverCapsExtension" in CAPS,
        "display-driver caps query has no implementation")
require("sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION) == sizeof(UINT32)" in CAPS,
        "display-driver caps extension is not pinned to the four-byte ABI")
require("AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION = 13" in TELEMETRY,
        "display-driver caps telemetry bit is absent or unstable")
display_caps = CAPS[CAPS.index("static NTSTATUS AgxwQueryDisplayDriverCapsExtension"):
                    CAPS.index("static NTSTATUS AgxwQueryNodePerfData")]
require("RtlZeroMemory(caps, Query->OutputDataSize);" in display_caps,
        "display-driver caps do not truthfully return an all-zero WDDM2 set")
require("STATUS_NOT_SUPPORTED" not in display_caps,
        "mandatory display-driver caps query can still be refused")
for raw_type, handler, telemetry_bit in (
    ("AGXW_QAI_NODEPERFDATA", "AgxwQueryNodePerfData",
     "AGXW_PROBE_QAI_NODEPERFDATA = 9"),
    ("AGXW_QAI_ADAPTERPERFDATA", "AgxwQueryAdapterPerfData",
     "AGXW_PROBE_QAI_ADAPTERPERFDATA = 10"),
    ("AGXW_QAI_ADAPTERPERFDATA_CAPS", "AgxwQueryAdapterPerfDataCaps",
     "AGXW_PROBE_QAI_ADAPTERPERFDATA_CAPS = 11"),
    ("AGXW_QAI_GPUVERSION", "AgxwQueryGpuVersion",
     "AGXW_PROBE_QAI_GPUVERSION = 12"),
):
    require(f"case {raw_type}:" in CAPS and handler in CAPS,
            f"{raw_type} remains a fatal admission refusal")
    require(telemetry_bit in TELEMETRY,
            f"{raw_type} telemetry bit is absent or unstable")
require("sizeof(struct agxw_node_perfdata_wire) == 40u" in CAPS,
        "WDDM 2.0 node-performance wire prefix is not pinned")
for token, value in (
    ("AGXW_QAI_NODEPERFDATA", "24"),
    ("AGXW_QAI_ADAPTERPERFDATA", "25"),
    ("AGXW_QAI_ADAPTERPERFDATA_CAPS", "26"),
    ("AGXW_QAI_GPUVERSION", "27"),
):
    require(f"#define {token} UINT32_C({value})" in CAPS,
            f"{token} raw WDK value is not pinned")
require("sizeof(struct agxw_adapter_perfdata_wire) == 56u" in CAPS,
        "adapter-performance wire ABI is not pinned")
require("data->PowerStateOverride = 1u;" in CAPS,
        "live FULL adapter does not report its powered state")
require("DxgkDdiSetPowerComponentFState" not in ENTRY,
        "zero-component driver registers an optional component-power DDI")
require("DxgkDdiCancelCommand" not in ENTRY,
        "CancelCommand is registered without CancelCommandAware")

require("InternalGpuVirtualAddressRangeStart = 0u" in CAPS and
        "InternalGpuVirtualAddressRangeEnd = 0u" in CAPS,
        "driver-private UAT carveout leaks into the OS internal-VA range")
require("D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE" in ENTRY and
        "? AGXW_ALLOC_PRIMARY" in ENTRY and
        ": AGXW_ALLOC_WRITEBACK" in ENTRY,
        "standard primary is not separated from cached non-primary policy")
require("info->FlagsWddm2.Cached = plan.primary ? 0u : plan.cached;" in MEMORY,
        "KMD output does not explicitly suppress Cached for a primary")
require("AGXW_RESOURCE_PRIVATE_VERSION" in ENTRY and
        "AGXW_ALLOC_PRIVATE_VERSION" in ENTRY,
        "standard allocation blobs do not use the current private ABI")
require("pCreateAllocation->Flags.Value & ~1u" in MEMORY,
        "CreateAllocation no longer admits exactly the WDK Resource flag")
require("UINT64_C(127)" in ENTRY and "UINT64_C(3)" in ENTRY,
        "cross-adapter pitch/height alignment is absent")
require("D3DDDIFMT_UNKNOWN" in ENTRY and "*AllocationSize = (uint64_t)width" in ENTRY,
        "cross-adapter byte-buffer geometry is absent")
require("DependentNodeOrdinalMask =" in ENTRY and
        "UINT32_C(1) << AGXW_NODE_3D" in ENTRY,
        "dependent-engine group does not include the sole reset node")

require("init.DxgkDdiRender = AgxwRender;" in ENTRY,
        "classic Render compatibility DDI is not registered")
require("AGXW_UNIMPLEMENTED_DDI(AgxwRender" not in ENTRY,
        "classic Render remains a refusal stub")
for token in (
    "AgxwRenderContextReady(",
    "agxw_submit_preflight_build(",
    "agxw_render_build(",
    "STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER",
    "STATUS_INVALID_USER_BUFFER",
):
    require(token in RENDER, f"classic Render omits {token}")
require("init.DxgkDdiPresent = AgxwPresent;" in ENTRY,
        "classic Present boundary is not registered")
for token in (
    "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK",
    "DXGK_PRESENT_SOURCE_INDEX",
    "AgxwGetAllocationPagingPlan(",
    "source_plan.shareable == 0u",
    "RtlZeroMemory(pPresent->pDmaBufferPrivateData",
    "return STATUS_SUCCESS;",
):
    require(token in RENDER, f"aliased redirected Present omits {token}")
require("STATUS_GRAPHICS_CANNOTCOLORCONVERT" in RENDER and
        "STATUS_NOT_IMPLEMENTED" not in RENDER,
        "non-aliased Present is not a legal fail-closed boundary")
require("init.DxgkDdiDescribeAllocation = AgxwDescribeAllocation;" in ENTRY,
        "cross-adapter resources lack DescribeAllocation")
for token in (
    "agxw_standard_desc_pack(",
    "agxw_standard_desc_unpack(",
    "D3DDDI_ROTATION_IDENTITY",
    "MultisampleMethod.NumSamples = 1u",
):
    require(token in ENTRY or token in MEMORY,
            f"DescribeAllocation geometry path omits {token}")

print("render-ddi-contract: OK (WDDM2 render table, QAI, translation, allocation)")
