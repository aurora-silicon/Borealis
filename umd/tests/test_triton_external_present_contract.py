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
            "AGXW_ALLOC_SHAREABLE | AGXW_ALLOC_WRITEBACK",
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
        self.assertNotIn("D3DKMTShareObjects", create)
        self.assertNotIn("OpenSharedResource", create)

    def test_present_fallback_copies_completed_pixels(self) -> None:
        for token in (
            "UsesCpuPresentCopy",
            "pPresentStaging",
            "D3D11_USAGE_STAGING",
            "D3D11_CPU_ACCESS_READ",
            "PresentAllocationSize",
            "DXGI may lazily create a shared rotation buffer",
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

    def test_owner_and_consumer_lifetimes_are_distinct(self) -> None:
        self.assertIn("BOOL                   OwnsKmResource;", TRITON)
        self.assertIn("D3DKMT_HANDLE          hKMResource;", TRITON)
        self.assertIn("r->OwnsKmResource = FALSE;", RESOURCE)
        self.assertIn("resource->OwnsKmResource = TRUE;", RESOURCE)
        destroy = RESOURCE[
            RESOURCE.index("tritonDestroyResource(") :
            RESOURCE.index("tritonOpenResource(")
        ]
        self.assertLess(
            destroy.index("ID3D11Texture2D_Release"),
            destroy.index("ID3D11Resource_Release"),
        )
        self.assertLess(
            destroy.index("ID3D11Resource_Release"),
            destroy.index("tritonDeallocateRuntimeResource"),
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
        self.assertIn("valid_paging || valid_present", submit)
        self.assertIn("pSubmitCommand->Flags.RedirectedPresent", submit)
        self.assertNotIn("DXGK_INTERRUPT_DMA_FAULTED", COMPLETION)


if __name__ == "__main__":
    unittest.main(verbosity=2)
