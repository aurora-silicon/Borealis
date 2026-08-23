#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static contract gate for the Aurora GPU in-process bridge.

The bridge (compat/tritonBridge.c, exported ABI compat/aurora_gpu_bridge.h) is
how Honeykrisp -- loaded beneath DXVK beneath this D3D11 UMD, in the same
process -- obtains the D3D runtime's kernel callback table and runtime device
handle, so a later increment can render on the runtime's D3DKMT device instead
of Honeykrisp's own. This gate pins the lifetime invariants that keep it
leak-free and the export surface Honeykrisp resolves by name.
"""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
BRIDGE_C = (ROOT / "umd/compat/tritonBridge.c").read_text(encoding="utf-8")
BRIDGE_H = (ROOT / "umd/compat/aurora_gpu_bridge.h").read_text(encoding="utf-8")
DDI = (ROOT / "umd/vendor/triton/tritonDDI.c").read_text(encoding="utf-8")
DEF = (ROOT / "umd/compat/AuroraD3D11Triton.def").read_text(encoding="utf-8")
BUILD = (ROOT / "umd/build-macos.sh").read_text(encoding="utf-8")
HK_BRIDGE = (
    ROOT / "gpu/honeykrisp-port/bridge/agx_d3dkmt_bridge.c"
).read_text(encoding="utf-8")
HK_DDI = (
    ROOT / "gpu/honeykrisp-port/bridge/agxw_bridge_ddi.h"
).read_text(encoding="utf-8")


class BridgeContract(unittest.TestCase):
    def test_exported_abi_is_wdk_free(self) -> None:
        # Honeykrisp cannot name D3DDDI_DEVICECALLBACKS, so the handoff is
        # opaque pointers plus a versioned struct.
        self.assertIn("AURORA_GPU_BRIDGE_ABI_VERSION", BRIDGE_H)
        self.assertIn("const void *callbacks;", BRIDGE_H)
        self.assertIn("void *hRTDevice;", BRIDGE_H)
        # The callback table is opaque: no WDK/Windows header is pulled in, so
        # a Honeykrisp TU that includes this compiles without <d3dumddi.h>.
        # (The type name may appear in a comment explaining the opaque
        # pointer; what matters is it is never #included or used as a field
        # type.)
        for forbidden_include in ("windows.h", "d3dumddi", "d3dkmthk",
                                  "d3d10umddi"):
            self.assertNotIn(f"#include <{forbidden_include}", BRIDGE_H)
            self.assertNotIn(f'#include "{forbidden_include}', BRIDGE_H)
        self.assertNotIn("D3DDDI_DEVICECALLBACKS callbacks", BRIDGE_H)
        # The module name Honeykrisp will GetModuleHandleA / GetProcAddress.
        self.assertIn('"AuroraD3D11Triton.dll"', BRIDGE_H)

    def test_device_and_resource_entry_points_exported(self) -> None:
        for name in (
            "AuroraGpuBridgeAcquireCurrentThread",
            "AuroraGpuBridgeAcquireSingleActive",
            "AuroraGpuBridgeCount",
            "AuroraGpuResourceBridgeAcquireCurrentThread",
            "AuroraGpuResourceBridgeCompleteCurrentThread",
        ):
            self.assertIn(name, DEF)
            self.assertIn(name, BRIDGE_C)
            # The build audit must assert each exported name explicitly.
            self.assertIn(name, BUILD)

    def test_registry_committed_only_after_success(self) -> None:
        # Begin reserves a revocable entry for a nested factory worker, but the
        # long-lived count is promoted only in Commit after full S_OK.
        begin = BRIDGE_C[BRIDGE_C.index("tritonBridgeBeginHandoff"):]
        begin = begin[: begin.index("tritonBridgeCommit")]
        self.assertNotIn("g_bridge_count++", begin)
        commit = BRIDGE_C[BRIDGE_C.index("void\ntritonBridgeCommit"):]
        commit = commit[: commit.index("tritonBridgeUnpublish")]
        self.assertIn("g_bridge_count++", commit)

    def test_factory_worker_can_acquire_sole_reservation(self) -> None:
        acquire = BRIDGE_C[
            BRIDGE_C.index("AuroraGpuBridgeAcquireSingleActive") :
            BRIDGE_C.index("AuroraGpuBridgeCount")
        ]
        self.assertIn("if (g_bridge[i].in_use)", acquire)
        self.assertIn("if (in_use_count == 1u)", acquire)
        self.assertIn("tritonBridgeFill(out, &g_bridge[sole_slot])", acquire)
        self.assertNotIn("g_bridge_count == 1", acquire)

    def test_abi_version_checked_on_every_acquire(self) -> None:
        # A stale consumer with a different ABI must be refused, not fed a
        # mismatched struct.
        self.assertEqual(
            BRIDGE_C.count("out->abi_version != AURORA_GPU_BRIDGE_ABI_VERSION"),
            3,
        )

    def test_wired_into_createdevice_lifecycle(self) -> None:
        self.assertIn("tritonBridgeBeginHandoff(p);", DDI)
        self.assertIn("tritonBridgeCommit(p);", DDI)
        self.assertIn("tritonBridgeUnpublish(p);", DDI)
        self.assertIn('#include "tritonBridge.h"', DDI)

    def test_begin_precedes_factory_commit_follows(self) -> None:
        begin = DDI.index("tritonBridgeBeginHandoff(p);")
        # Anchor on the call site, not the prototype earlier in the file.
        factory = DDI.index("HRESULT hr = npt_d3d11_create_device_internal(")
        commit = DDI.index("tritonBridgeCommit(p);")
        # Handoff must be visible to the nested vkCreateDevice, so it precedes
        # the factory; the registry promotion must follow full construction.
        self.assertLess(begin, factory)
        self.assertLess(factory, commit)

    def test_unpublish_covers_failure_and_destroy(self) -> None:
        # Every post-BeginHandoff failure return and DestroyDevice must retire
        # the bridge (no dangling pD in the registry).
        self.assertGreaterEqual(DDI.count("tritonBridgeUnpublish(p);"), 4)

    def test_no_runtime_callback_invoked_in_publisher(self) -> None:
        # The publisher only stores pointers; invoking a callback here would
        # reintroduce exactly the coupling the bridge exists to make explicit.
        for forbidden in ("pfnAllocateCb", "pfnCreatePagingQueueCb",
                          "pfnMakeResidentCb", "pfnSubmitCommandCb"):
            self.assertNotIn(forbidden, BRIDGE_C)

    def test_resource_handoff_is_same_thread_single_claim(self) -> None:
        for token in (
            "tritonBridgeBeginResource",
            "tritonBridgeEndResource",
            "g_resource_tls",
            "scope->claimed",
            "scope->completed",
            "scope->consumer_expected",
            "HONEYKRISP_RT_DEVICE",
            "return ok ? 1 : ((claimed || consumer_expected) ? -1 : 0);",
            "scope->owner->hRTDevice.handle != out->hRTDevice",
            "scope->hRTResource != result->hRTResource",
        ):
            self.assertIn(token, BRIDGE_C)
        self.assertIn("AURORA_GPU_RESOURCE_BRIDGE_ABI_VERSION", BRIDGE_H)
        self.assertIn("allocation_flags_set", BRIDGE_H)
        self.assertIn("allocation_flags_clear", BRIDGE_H)
        self.assertIn("allocation_reserved", BRIDGE_H)

    def test_resource_destroy_uses_exact_callback_lifetime_shape(self) -> None:
        destroy = HK_BRIDGE[HK_BRIDGE.index("impl_destroy_allocation2(") :]
        destroy = destroy[: destroy.index("impl_make_resident(")]
        self.assertIn("AGXW_DDI_DESTROY_UMD_FLAGS_ALL", destroy)
        self.assertIn("if (a->hResource != 0)", destroy)
        self.assertIn("agxw_bridge_resource_lookup(p, a->hResource)", destroy)
        self.assertIn("agxw_bridge_resource_free(p, a->hResource)", destroy)
        self.assertIn("return freed ? 0 : AGXW_STATUS_INVALID_PARAMETER", destroy)
        self.assertIn(".hResource = NULL", destroy)
        self.assertIn(".NumAllocations = a->AllocationCount", destroy)
        self.assertIn(".HandleList = a->phAllocationList", destroy)
        self.assertIn(".Flags = a->Flags", destroy)
        self.assertNotIn("runtime_resource", destroy)
        self.assertNotIn("resource->borrowed", destroy)
        self.assertIn("AGXW_DDI_DESTROY_ASSUME_NOT_IN_USE", HK_DDI)
        self.assertIn("AGXW_DDI_DESTROY_SYNCHRONOUS", HK_DDI)

    def test_bridge_supports_atomic_diagnostics_and_direct_donor_ownership(self) -> None:
        create = HK_BRIDGE[HK_BRIDGE.index("impl_create_allocation2(") :]
        create = create[: create.index("impl_destroy_allocation2(")]
        for token in (
            "donor_handoff",
            "AGXW_ALLOC_SCANOUT_DONOR",
            "atomic_resource_private.allocation_count = 2",
            ".NumAllocations = atomic_pair ? 2u : a->NumAllocations",
            ".pAllocationInfo2 = atomic_pair ? atomic_info : a->pAllocationInfo2",
            ".hResource = resource_handoff ? handoff.hRTResource : NULL",
            "valid_bytes + AGXW_WDDM_LARGE_PAGE_MASK",
            "~(uint64_t)AGXW_WDDM_LARGE_PAGE_MASK",
            ".allocation_size = handoff_allocation_size",
            ".secondary_hAllocation = secondary_handle",
            "c.hKMResource, first_handle",
        ):
            self.assertIn(token, create)

    def test_create_and_provider_lifetime_contracts(self) -> None:
        create = HK_BRIDGE[HK_BRIDGE.index("impl_create_allocation2(") :]
        create = create[: create.index("impl_destroy_allocation2(")]
        self.assertIn("AGX_KMT_CREATEALLOC_ALLOWNOTZEROED", create)
        self.assertNotIn("AGXW_DDI_DESTROY_UMD_FLAGS_ALL", create)
        self.assertIn("create_flags_allowed", create)
        uninstall = HK_BRIDGE[HK_BRIDGE.index("agx_d3dkmt_bridge_uninstall(") :]
        self.assertIn("agxw_bridge_resource_count(provider)", uninstall)
        self.assertIn("SEVERE RESOURCE LEAK", uninstall)
        self.assertIn("assert(live_resources == 0", uninstall)


if __name__ == "__main__":
    unittest.main()
