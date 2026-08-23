#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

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
HK_RUNTIME_RESOURCE = (
    ROOT / "gpu/honeykrisp-port/bridge/hk_runtime_resource.bridge.diff"
).read_text(encoding="utf-8")


class ExternalPresentContract(unittest.TestCase):
    def test_shared_resource_ownership_is_flushed_not_rejected(self) -> None:
        start = DXGI.index("tritonDxgiResolveSharedResource(")
        end = DXGI.index("\nstatic HRESULT APIENTRY", start + 1)
        resolve = DXGI[start:end]
        self.assertIn("ID3D11DeviceContext1_Flush(pD->pCtx1);", resolve)
        self.assertIn("return S_OK;", resolve)
        self.assertNotIn("DXGI_ERROR_UNSUPPORTED", resolve)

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

    def test_direct_scanout_uses_one_runtime_allocation_and_borrowed_import(self) -> None:
        direct_allocate = RESOURCE[
            RESOURCE.index("/* Create the one legal direct-scanout resource shape") :
            RESOURCE.index("tritonRunDirectScanoutProbe(")
        ]
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        for token in (
            "resource_private.allocation_count = 1u",
            "AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SHAREABLE |",
            "AGXW_ALLOC_DIRECT_SCANOUT",
            "info.Flags.Primary = 1u",
            "allocate.hResource = hRTResource.handle",
            "allocate.NumAllocations = 1u",
            "info.hAllocation == 0u",
            "0.1.651",
            "STATUS_FATAL_MEMORY_EXHAUSTION",
        ):
            self.assertIn(token, direct_allocate)
        self.assertEqual(direct_allocate.count("pfnAllocateCb("), 1)
        for forbidden in (
            "AGXW_ALLOC_SCANOUT_DONOR",
            "AGXW_ALLOC_ADOPT_EXISTING",
            "AGXW_ALLOC_PITCH_ALIGN128",
            "AcquireSRWLockExclusive",
        ):
            self.assertNotIn(forbidden, direct_allocate)

        allocate = create.index("tritonAllocateDirectScanout(")
        imported = create.index("tritonOpenLocalAllocationTexture(", allocate)
        measured = create.index("tritonMeasureTextureObject(", imported)
        published = create.index("resource->IsLinearScanout = TRUE;", measured)
        returned = create.index("return S_OK;", published)
        ordinary_bridge = create.index("tritonBridgeBeginResource(", returned)
        self.assertLess(allocate, imported)
        self.assertLess(imported, measured)
        self.assertLess(measured, published)
        self.assertLess(published, returned)
        self.assertLess(returned, ordinary_bridge)
        self.assertIn("pD, &desc, native_allocation, &borrowed_resource", create)
        self.assertIn("resource->hKMAllocation = native_allocation;", create)
        self.assertIn("resource->OwnsKmResource = TRUE;", create)
        self.assertIn("resource->DeallocateByRuntimeResource = TRUE;", create)
        self.assertIn("external: DIRECT SCANOUT", create)
        # The ordinary one-allocation bridge remains for non-scanout shared
        # resources. It must not synthesize a hidden secondary allocation.
        self.assertIn("0u, 0u, 0u, 0u, 0u);", create)
        direct = create[allocate:returned]
        self.assertNotIn("tritonBridgeBeginResource(", direct)
        self.assertNotIn("bridge_secondary_enabled", direct)
        self.assertNotIn(
            "AGXW_ALLOC_PRIMARY | AGXW_ALLOC_SCANOUT_DONOR", direct
        )

    def test_scanout_classification_is_structural_not_process_specific(self) -> None:
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        for token in (
            "tritonIsDirectScanoutCandidate",
            "width != primary->ModeDesc.Width",
            "height != primary->ModeDesc.Height",
            "args->Format != primary->ModeDesc.Format",
            "primary->VidPnSourceId == D3DDDI_ID_UNINITIALIZED",
            "DXGI_DDI_MODE_ROTATION_IDENTITY",
            "DXGI_DDI_MODE_SCALING_CENTERED",
            "DXGI_DDI_MODE_SCANLINE_ORDER_PROGRESSIVE",
            "D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_RENDER_TARGET",
            "linear_candidate = scanout_candidate",
        ):
            self.assertIn(token, RESOURCE)
        # Executable gating is forbidden in the production scanout classifier.
        # A separately double-gated disposable ABI probe may inspect its own
        # image name elsewhere in this translation unit.
        classifier = RESOURCE[
            RESOURCE.index("tritonIsDirectScanoutCandidate(") :
            RESOURCE.index("tritonIsAllocatePairProbeImage(")
        ]
        self.assertNotIn("GetModuleFileNameA(NULL", classifier)
        self.assertNotIn('lstrcmpiA(base, "dwm.exe")', classifier)
        self.assertNotIn('"dwm.exe"', RESOURCE)
        direct = create[
            create.index("if (linear_candidate) {") :
            create.index("native_desc = desc;")
        ]
        self.assertIn("tritonAllocateDirectScanout(", direct)
        self.assertNotIn("GetModuleFileNameA", direct)
        self.assertNotIn("tritonIsAllocatePairProbeImage", direct)

    def test_native_primary_keeps_bridge_rounded_allocation_size(self) -> None:
        """The legacy layout probe must not overwrite the bridge plan size."""
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        native = create.index("if (native_owned)")
        legacy = create.index("if (linear_candidate && !linear_scanout)", native)
        fallback_allocate = create.index(
            "hr = pD->KTCallbacks.pfnAllocateCb", legacy
        )
        self.assertLess(native, legacy)
        self.assertLess(legacy, fallback_allocate)

    def test_present_fallback_copies_completed_pixels(self) -> None:
        for token in (
            "UsesCpuPresentCopy",
            "pPresentStaging",
            "D3D11_USAGE_STAGING",
            "D3D11_CPU_ACCESS_READ",
            "PresentAllocationSize",
            "Non-primaries only: the CPU-present-copy shadow model",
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
        allocate = create.index("tritonAllocateDirectScanout(")
        for token in (
            "primary = args->pPrimaryDesc != NULL &&",
            "(args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;",
            "presentable = primary;",
            "args->pPrimaryDesc->DriverFlags = 0u;",
            "TRITON_D3D11_MISC_LINEAR_EXPORT",
        ):
            self.assertIn(token, create)
            self.assertLess(create.index(token), allocate)
        self.assertIn(
            'gdpa(vk_device, "vkGetImageSubresourceLayout")', RESOURCE
        )
        imported = create.index("tritonOpenLocalAllocationTexture(", allocate)
        measured = create.index("tritonMeasureTextureObject(", imported)
        layout = create.index("linear_layout.offset != 0u", measured)
        published = create.index("resource->IsLinearScanout = TRUE;", layout)
        self.assertLess(allocate, imported)
        self.assertLess(imported, measured)
        self.assertLess(measured, layout)
        self.assertLess(layout, published)
        self.assertGreater(
            create.index("resource->DeallocateByRuntimeResource = TRUE;"), published
        )
        self.assertIn("linear_layout.rowPitch != scanout_row_bytes", create)
        self.assertIn("linear_layout.size < scanout_used_bytes", create)
        self.assertIn("resource->hKMAllocation = native_allocation;", create)
        self.assertIn("direct scanout REFUSED", create)
        self.assertIn("if (linear_scanout) {", create)
        self.assertIn("if (!primary) {", create)
        self.assertIn("hr = DXGI_ERROR_UNSUPPORTED;", create)
        # FAIL CLOSED: once the direct allocation exists, a bad borrowed
        # import or layout releases the borrowed texture, retires the runtime
        # resource, and returns before the ordinary bridge can observe it.
        reject = create.index("external: DIRECT import/layout REFUSED")
        cleanup = create.index("tritonDeallocateRuntimeResource(", reject)
        reject_return = create.index("return FAILED(hr) ? hr", cleanup)
        ordinary_bridge = create.index("tritonBridgeBeginResource(")
        self.assertLess(reject, cleanup)
        self.assertLess(cleanup, reject_return)
        self.assertLess(reject_return, ordinary_bridge)
        # The old primary-shaped CPU-fallback entry is now unreachable and
        # must deallocate-and-refuse instead of joining the fallback block.
        dead_primary = create.index(
            "Unreachable: a non-adoptable primary already failed the create")
        self.assertLess(create.index("goto fail;", dead_primary),
                        create.index("D3D11_USAGE_STAGING"))
        self.assertIn("SetDisplayModeCb begin allocation=", DXGI)
        self.assertIn("SetDisplayModeCb end allocation=", DXGI)
        self.assertIn(
            "AGXW_ALLOC_SHAREABLE |\n"
            "        (primary ? AGXW_ALLOC_PRIMARY : 0u) |",
            create,
        )

    def test_direct_scanout_waits_for_render_completion(self) -> None:
        for token in (
            "tritonPresentFlushAndWait(pD, src->IsLinearScanout)",
            "direct_scanout ? \"direct\" : \"redirected\"",
            "render queue has completed its writes",
            "hr = ID3D11DeviceContext4_Signal(",
            "signal failed hr=0x%08lx value=%llu",
            "completed=%llu removed=0x%08lx",
        ):
            self.assertIn(token, DXGI)
        wait = DXGI[
            DXGI.index("tritonPresentFlushAndWait(") :
            DXGI.index("tritonCopyPresentToRuntimeAllocation(")
        ]
        self.assertLess(
            wait.index("hr = ID3D11DeviceContext4_Signal("),
            wait.index("ID3D11DeviceContext1_Flush(pD->pCtx1)"),
        )
        self.assertLess(
            wait.index("if (FAILED(hr))"),
            wait.index("ID3D11DeviceContext1_Flush(pD->pCtx1)"),
        )
        submit = DXGI[
            DXGI.index("tritonSubmitPresent(") :
            DXGI.index("tritonDxgiPresent(")
        ]
        self.assertLess(
            submit.index("tritonPresentFlushAndWait"),
            submit.index("hr = pD->pfnPresentCb"),
        )
        self.assertNotIn("tritonPresentFlushDirect", DXGI)
        self.assertIn("BOOL                   IsLinearScanout;", TRITON)

    def test_redirected_present_waits_for_render_completion(self) -> None:
        for token in (
            "ID3D11Device5_CreateFence",
            "ID3D11DeviceContext4_Signal",
            "ID3D11Fence_SetEventOnCompletion",
            "present-fence: completion gate ready",
            "dependency is represented by a validated kernel/GPU fence",
            "device5, 0u, (D3D11_FENCE_FLAG)0u",
        ):
            self.assertIn(token, DXGI)
        self.assertNotIn("device5, 0u, D3D11_FENCE_FLAG_NONE", DXGI)
        submit = DXGI[
            DXGI.index("tritonSubmitPresent(") :
            DXGI.index("tritonDxgiPresent(")
        ]
        self.assertLess(
            submit.index("hr = tritonPresentFlushAndWait("),
            submit.index("hr = pD->pfnPresentCb"),
        )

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
        for token in (
            "aurora_runtime_resource && dedicated_info != NULL",
            "dedicated_image->aurora_tight_linear",
            "AGX_BO_SCANOUT_DONOR",
            "~(uint32_t)AGX_BO_WRITEBACK",
        ):
            self.assertIn(token, HK_RUNTIME_RESOURCE)

    def test_owner_and_consumer_lifetimes_are_distinct(self) -> None:
        self.assertIn("BOOL                   OwnsKmResource;", TRITON)
        self.assertIn("D3DKMT_HANDLE          hKMResource;", TRITON)
        self.assertIn("r->OwnsKmResource = FALSE;", RESOURCE)
        self.assertIn("resource->OwnsKmResource = TRUE;", RESOURCE)
        destroy = RESOURCE[
            RESOURCE.index("tritonDestroyResource(") :
            RESOURCE.index("tritonOpenResource(")
        ]
        # Honeykrisp's token is borrowed: releasing the texture drops only the
        # token. The outer runtime resource then retires the one allocation.
        self.assertIn("r->hAllocationRTResource", destroy)
        self.assertIn("r->DeallocateByRuntimeResource ? 0u : r->hKMAllocation", destroy)
        self.assertLess(
            destroy.index("ID3D11Texture2D_Release"),
            destroy.index("ID3D11Resource_Release"),
        )
        self.assertLess(
            destroy.index("ID3D11Resource_Release"),
            destroy.rindex("tritonDeallocateRuntimeResource"),
        )
        self.assertIn("pD, owner,", destroy)
        self.assertIn("r->DeallocateByRuntimeResource ? 0u", destroy)

    def test_native_bridge_resource_has_one_authoritative_runtime_owner(self) -> None:
        create = RESOURCE[
            RESOURCE.index("tritonCreateAliasedTexture2D(") :
            RESOURCE.index("tritonBuildInitData(")
        ]
        ordinary = create[
            create.index("} else {", create.index("if (scanout_candidate)")) :
            create.index("return S_OK;", create.index("if (scanout_candidate)"))
        ]
        for token in (
            "resource->hAllocationRTResource = hRTResource;",
            "resource->OwnsKmResource = TRUE;",
            "resource->DeallocateByRuntimeResource = TRUE;",
            "Honeykrisp owns only the bridge token",
        ):
            self.assertIn(token, ordinary)
        self.assertNotIn("resource->OwnsKmResource = FALSE;", ordinary)

        rejected = create[
            create.index("external: NATIVE resource REJECTED") :
            create.index("if (scanout_candidate) {", create.index(
                "external: NATIVE resource REJECTED"))
        ]
        self.assertLess(
            rejected.index("ID3D11Texture2D_Release"),
            rejected.index("tritonDeallocateRuntimeResource"),
        )
        self.assertIn("pD, hRTResource.handle, 0u", rejected)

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

    def test_runtime_device_open_uses_the_already_open_allocation(self) -> None:
        opened = RESOURCE[
            RESOURCE.index("tritonOpenResource(") :
            RESOURCE.index("tritonResourceMap(")
        ]
        self.assertIn("tritonBridgeRuntimeDeviceRequested()", opened)
        self.assertIn("open via runtime allocation", opened)
        self.assertIn("fallback NT share", opened)
        runtime_branch = opened[
            opened.index("if (tritonBridgeRuntimeDeviceRequested())") :
            opened.index("} else {")
        ]
        self.assertLess(
            runtime_branch.index("tritonOpenLocalAllocationTexture"),
            runtime_branch.index("tritonOpenNtShareTexture"),
        )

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
            "source_plan.shareable == 0u",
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
        self.assertNotIn(
            "data.InterruptType = DXGK_INTERRUPT_DMA_FAULTED", COMPLETION
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
