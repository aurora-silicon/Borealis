#!/usr/bin/env python3
"""Static ownership gate for Triton -> DXVK -> Honeykrisp presentation."""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
RESOURCE = (ROOT / "umd/compat/tritonResource.c").read_text(encoding="utf-8")
PRESENT = (ROOT / "umd/compat/tritonPresent.c").read_text(encoding="utf-8")
DXGI = (ROOT / "umd/compat/tritonDxgi.c").read_text(encoding="utf-8")
TRITON = (ROOT / "umd/vendor/triton/triton.h").read_text(encoding="utf-8")
MEMORY = (ROOT / "drivers/AppleAgxWddm/core/agxw_memory.c").read_text(
    encoding="utf-8"
)
RENDER = (ROOT / "drivers/AppleAgxWddm/km/AppleAgxWddmRender.c").read_text(
    encoding="utf-8"
)
COMPLETION = (
    ROOT / "drivers/AppleAgxWddm/km/AppleAgxWddmCompletion.c"
).read_text(encoding="utf-8")
DXVK_LOCAL_IMPORT = (
    ROOT / "gpu/dxvk-port/patches/0002-umd-local-d3dkmt-allocation-import.patch"
).read_text(encoding="utf-8")
DXVK_LINEAR_IMPORT = (
    ROOT / "gpu/dxvk-port/patches/0005-umd-linear-scanout-import.patch"
).read_text(encoding="utf-8")
DXVK_SCANOUT_STRIDE = (
    ROOT / "gpu/dxvk-port/patches/0006-request-exact-scanout-stride.patch"
).read_text(encoding="utf-8")
HK_SCANOUT_STRIDE = (
    ROOT
    / "gpu/honeykrisp-port/patches/0059-honor-exact-Aurora-scanout-stride.patch"
).read_text(encoding="utf-8")
HK_LOCAL_IMPORT = (
    ROOT
    / "gpu/honeykrisp-port/patches/0050-import-borrowed-local-D3DKMT-allocation.patch"
).read_text(encoding="utf-8")


class ExternalPresentContract(unittest.TestCase):
    def test_one_allocation_is_shared_and_imported(self) -> None:
        for token in (
            "pfnAllocateCb(",
            "struct agxw_resource_private resource_private",
            "allocate.pPrivateDriverData = &resource_private",
            "resource_private.allocation_count = 1u",
            "TRITON_IID_IDXGIVkInteropDevice1",
            "CreateTexture2DFromD3DKMTAllocation",
            "tritonOpenLocalAllocationTexture(",
            "pD, &desc, info.hAllocation, &resource->pResource",
            'GetModuleHandleA("vulkan-1.dll")',
            'GetProcAddress(loader, "vkGetDeviceProcAddr")',
            "vkGetImageMemoryRequirements",
            "primary ? 0u : AGXW_ALLOC_WRITEBACK",
            "primary ? AGXW_ALLOC_PRIMARY : 0u",
            "agxw_standard_desc_pack(",
        ):
            self.assertIn(token, RESOURCE)
        self.assertNotIn('GetModuleHandleA("vulkan_asahi.dll")', RESOURCE)
        self.assertNotIn("vk_icdGetInstanceProcAddr", RESOURCE)
        self.assertNotIn("tritonShareKmObject(allocate.hKMResource", RESOURCE)
        self.assertNotIn("shared/present resource refused", RESOURCE)
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        # The create path never minted an NT share from the runtime RESOURCE
        # handle (hKMResource is 0 on create); the measured-dead bare
        # allocation-handle probe survives only in the non-primary branch.
        self.assertNotIn("tritonShareKmObject(allocate.hKMResource", create)
        self.assertNotIn("OpenSharedResource", create)

    def test_present_fallback_copies_completed_pixels(self) -> None:
        for token in (
            "UsesCpuPresentCopy",
            "pPresentStaging",
            "D3D11_USAGE_STAGING",
            "D3D11_CPU_ACCESS_READ",
            "PresentAllocationSize",
            "Primaries use the synchronized linear shadow model",
        ):
            self.assertIn(token, RESOURCE + TRITON)
        self.assertNotIn("if (!presentable)\n            goto fail;", RESOURCE)
        for token in (
            "tritonCopyPresentToRuntimeAllocation",
            "ID3D11DeviceContext1_CopyResource",
            "ID3D11DeviceContext1_Map",
            "pfnLock2Cb",
            "pfnUnlock2Cb",
            "memcpy(",
        ):
            self.assertIn(token, DXGI)
        submit = DXGI[
            DXGI.index("tritonSubmitPresent(") :
            DXGI.index("tritonDxgiPresent(")
        ]
        self.assertLess(
            submit.index("tritonCopyPresentToRuntimeAllocation"),
            submit.index("hr = pD->pfnPresentCb"),
        )

    def test_primary_is_declared_before_allocate_and_measures_linear_layout(self) -> None:
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        allocate = create.index("pD->KTCallbacks.pfnAllocateCb(")
        for token in (
            "primary = args->pPrimaryDesc != NULL &&",
            "(args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;",
            "presentable = primary;",
            "info.Flags.Primary = primary ? 1u : 0u;",
            "info.VidPnSourceId = args->pPrimaryDesc->VidPnSourceId;",
            "args->pPrimaryDesc->DriverFlags = 0u;",
            "TRITON_D3D11_MISC_LINEAR_EXPORT",
            "linear_layout.offset == 0u",
            "linear_layout.rowPitch == scanout_row_bytes",
            "linear_layout.size >= scanout_used_bytes",
        ):
            self.assertIn(token, create)
            self.assertLess(create.index(token), allocate)
        self.assertIn(
            'gdpa(vk_device, "vkGetImageSubresourceLayout")', RESOURCE
        )
        self.assertGreater(
            create.index("resource->IsLinearScanout = TRUE;"), allocate
        )
        # Scanout-donor adoption: the REAL DXVK texture is created and
        # measured BEFORE pfnAllocateCb, the allocation carries
        # AGXW_ALLOC_ADOPT_EXISTING, and a refused adoption fails the create
        # rather than falling back to the dead CPU-copy primary.
        for token in (
            "tritonMeasureTextureObject(",
            "pD, scanout_texture, &allocation_size, &linear_layout",
            "(linear_scanout ? AGXW_ALLOC_ADOPT_EXISTING : 0u)",
        ):
            self.assertIn(token, create)
            self.assertLess(create.index(token), allocate)
        self.assertGreater(
            create.index("resource->UsesAdoptedScanout = TRUE;"), allocate
        )
        self.assertIn("adopt scanout REFUSED", create)
        self.assertIn("if (linear_scanout) {", create)
        self.assertIn("if (!primary) {", create)
        self.assertIn("hr = DXGI_ERROR_UNSUPPORTED;", create)
        self.assertIn("SetDisplayModeCb begin allocation=", DXGI)
        self.assertIn("SetDisplayModeCb end allocation=", DXGI)
        self.assertIn(
            "AGXW_ALLOC_SHAREABLE |\n"
            "        (primary ? AGXW_ALLOC_PRIMARY : 0u) |",
            create,
        )

    def test_direct_scanout_fails_closed_without_gpu_completion(self) -> None:
        for token in (
            "tritonPresentEnsureFenceLocked",
            "ID3D11Device5_CreateFence",
            "ID3D11DeviceContext4_Signal",
            "ID3D11Fence_SetEventOnCompletion",
            "tritonPresentFlushAndWait",
            "if (src->IsLinearScanout)",
            "return DXGI_ERROR_UNSUPPORTED;",
            "hr = DXGI_ERROR_DEVICE_HUNG;",
        ):
            self.assertIn(token, DXGI)
        submit = DXGI[
            DXGI.index("tritonSubmitPresent(") :
            DXGI.index("tritonDxgiPresent(")
        ]
        self.assertLess(
            submit.index("tritonPresentFlushAndWait"),
            submit.index("hr = pD->pfnPresentCb"),
        )
        self.assertIn("BOOL                   IsLinearScanout;", TRITON)

    def test_dxvk_private_flag_is_stripped_and_forces_linear_tiling(self) -> None:
        for token in (
            "D3D11_RESOURCE_MISC_AURORA_LINEAR_EXPORT",
            "m_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_AURORA_LINEAR_EXPORT",
            "forceLinearExport",
            "CheckImageSupport(&imageInfo, VK_IMAGE_TILING_LINEAR)",
            "imageInfo.tiling = VK_IMAGE_TILING_LINEAR",
            "Invalid Aurora linear scanout texture",
        ):
            self.assertIn(token, DXVK_LINEAR_IMPORT)

    def test_private_tight_stride_contract_is_exact_and_consumed(self) -> None:
        for token in (
            "auroraLinearRowPitch",
            "m_desc.Width * 4u",
            "VkStructureType(0x7ff84158u)",
            "std::exchange(imageInfo.pNext, &auroraLinearInfo)",
        ):
            self.assertIn(token, DXVK_SCANOUT_STRIDE)
        for token in (
            "HK_AURORA_TIGHT_LINEAR_IMAGE_STYPE",
            "requested_stride_B != tight_stride_B",
            "(requested_stride_B & 15u) != 0",
            "common_info.pNext = aurora->pNext",
            "pCreateInfo = &common_info",
            "uint32_t linear_stride_B = aurora_stride_B",
        ):
            self.assertIn(token, HK_SCANOUT_STRIDE)

    def test_owner_and_consumer_lifetimes_are_distinct(self) -> None:
        self.assertIn("BOOL                   OwnsKmResource;", TRITON)
        self.assertIn("D3DKMT_HANDLE          hKMResource;", TRITON)
        self.assertIn("r->OwnsKmResource = FALSE;", RESOURCE)
        self.assertIn("resource->OwnsKmResource = TRUE;", RESOURCE)
        destroy = RESOURCE[
            RESOURCE.index("tritonDestroyResource(") :
            RESOURCE.index("tritonOpenResource(")
        ]
        # ADOPTED scanout resources deallocate the runtime allocation (the
        # adopter) BEFORE releasing the DXVK donor texture: the KMD severs the
        # pairing if the donor dies first.  Every other resource keeps the
        # original texture-first order because a borrowed local import's DXVK
        # texture references the runtime allocation it wraps.
        self.assertIn("r->UsesAdoptedScanout && r->OwnsKmResource", destroy)
        self.assertLess(
            destroy.index("r->UsesAdoptedScanout && r->OwnsKmResource"),
            destroy.index("tritonDeallocateRuntimeResource"),
        )
        self.assertLess(
            destroy.index("tritonDeallocateRuntimeResource"),
            destroy.index("ID3D11Texture2D_Release"),
        )
        self.assertLess(
            destroy.index("ID3D11Texture2D_Release"),
            destroy.index("ID3D11Resource_Release"),
        )
        self.assertLess(
            destroy.index("ID3D11Resource_Release"),
            destroy.rindex("tritonDeallocateRuntimeResource"),
        )

    def test_resource_and_allocation_handle_domains_do_not_mix(self) -> None:
        self.assertIn("resource->hKMResource = allocate.hKMResource;", RESOURCE)
        self.assertIn("r->hKMResource = pArgs->hKMResource.handle;", RESOURCE)
        self.assertIn(
            "tritonShareKmObject(pArgs->hKMResource.handle, &shared_handle)",
            RESOURCE,
        )
        self.assertNotIn(
            "tritonShareKmObject(open_info->hAllocation, &shared_handle)",
            RESOURCE,
        )
        for token in (
            "kmResource = first->hKMResource;",
            "a->hKMResource = b->hKMResource;",
            "last->hKMResource = kmResource;",
        ):
            self.assertIn(token, DXGI)

    def test_local_import_tag_and_borrowed_owner_are_end_to_end(self) -> None:
        tag = "0x4157584c00000000"
        self.assertIn(tag, DXVK_LOCAL_IMPORT)
        self.assertIn(tag, HK_LOCAL_IMPORT)
        for token in (
            "CreateTexture2DFromD3DKMTAllocation",
            "D3D11_RESOURCE_MISC_SHARED",
            "taggedHandle",
        ):
            self.assertIn(token, DXVK_LOCAL_IMPORT)
        for token in (
            "agx_d3dkmt_bo_import_local",
            ".borrowed = true",
            "if (record->borrowed)",
            "agx_d3dkmt_local_allocation_handle(win32_handle)",
        ):
            self.assertIn(token, HK_LOCAL_IMPORT)

    def test_present_context_is_vm_only(self) -> None:
        for token in (
            "pfnCreateContextVirtualCb",
            "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK",
            "private_data.usc_exec_base = AGXW_VM_USER_START",
            "cc.EngineAffinity = 1u",
        ):
            self.assertIn(token, PRESENT)

    def test_kmd_accepts_exact_shared_alias(self) -> None:
        self.assertIn("resource_blob_size == 0u", MEMORY)
        self.assertIn("allocation->flags & AGXW_ALLOC_SHAREABLE", MEMORY)
        for token in (
            "AGXW_CONTEXT_PRIVATE_FLAG_VA_INTERLOCK",
            "AgxwGetAllocationPagingPlan(",
            "source_plan.shareable != 0u",
            "return STATUS_SUCCESS;",
        ):
            self.assertIn(token, RENDER)

    def test_empty_present_packet_completes_without_reserved_fault(self) -> None:
        submit = COMPLETION[
            COMPLETION.index("NTSTATUS AgxwSubmitCommand(") :
            COMPLETION.index("NTSTATUS AgxwQueryCurrentFence(")
        ]
        self.assertIn("pSubmitCommand->Flags.Paging\n"
                      "              ? AgxwCompletionEnqueuePagingFence(",
                      submit)
        self.assertIn(": AgxwCompletionEnqueueImmediateFence(", submit)
        self.assertIn("!valid_paging", submit)
        self.assertIn("!valid_present", submit)
        self.assertIn("pSubmitCommand->Flags.RedirectedPresent", submit)
        self.assertNotIn("DXGK_INTERRUPT_DMA_FAULTED", COMPLETION)


if __name__ == "__main__":
    unittest.main(verbosity=2)
