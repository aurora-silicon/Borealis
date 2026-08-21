#!/usr/bin/env python3
"""Contract checks for DXGI flip-chain identity rotation."""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
DXGI = (ROOT / "umd/compat/tritonDxgi.c").read_text(encoding="utf-8")
VIEW = (ROOT / "umd/vendor/triton/tritonView.c").read_text(encoding="utf-8")


class RotateViewsContract(unittest.TestCase):
    def test_resource_identities_rotate_left(self) -> None:
        rotate = DXGI[
            DXGI.index("tritonDxgiRotateResourceIdentities(") :
            DXGI.index("tritonDxgiBltCommon(")
        ]
        copy = rotate.index("a->pResource = b->pResource;")
        wrap = rotate.index("last->pResource = resource;")
        self.assertLess(copy, wrap)
        for field in (
            "pResource",
            "hKMResource",
            "hKMAllocation",
            "hAllocationRTResource",
            "hImportAlloc",
            "hImportResKmt",
            "pPresentStaging",
            "PresentAllocationSize",
            "ScanoutRowPitch",
            "IsShared",
            "IsPresentable",
            "OwnsKmResource",
            "HoldsDeviceRef",
            "UsesCpuPresentCopy",
            "IsLinearScanout",
        ):
            self.assertIn(f"a->{field} = b->{field};", rotate)
            self.assertIn(f"last->{field} =", rotate)
        self.assertIn(
            "a->DeallocateByRuntimeResource =\n"
            "            b->DeallocateByRuntimeResource;",
            rotate,
        )
        self.assertIn("last->DeallocateByRuntimeResource =", rotate)

    def test_rotation_reapplies_bound_views(self) -> None:
        rotate = DXGI[
            DXGI.index("tritonDxgiRotateResourceIdentities(") :
            DXGI.index("tritonDxgiBltCommon(")
        ]
        self.assertIn("tritonRotateResourceViews(", rotate)
        self.assertNotIn("tritonResourceRecreateViews(", rotate)

        for token in (
            "OMGetRenderTargets",
            "OMGetRenderTargetsAndUnorderedAccessViews",
            "CSGetUnorderedAccessViews",
            "VSGetShaderResources",
            "PSGetShaderResources",
            "GSGetShaderResources",
            "HSGetShaderResources",
            "DSGetShaderResources",
            "CSGetShaderResources",
            "tritonResourceRecreateViews(",
            "OMSetRenderTargetsAndUnorderedAccessViews",
            "OMSetRenderTargets(",
            "CSSetUnorderedAccessViews",
            "VSSetShaderResources",
            "PSSetShaderResources",
            "GSSetShaderResources",
            "HSSetShaderResources",
            "DSSetShaderResources",
            "CSSetShaderResources",
            "D3D11_KEEP_UNORDERED_ACCESS_VIEWS",
        ):
            self.assertIn(token, VIEW)

    def test_snapshot_precedes_recreation_and_rebind(self) -> None:
        rotate = VIEW[VIEW.index("tritonRotateResourceViews(") :]
        snapshot = rotate.index("OMGetRenderTargets(")
        recreate = rotate.index("tritonResourceRecreateViews(")
        rebind = rotate.index("OMSetRenderTargets(")
        release = rotate.index("ID3D11RenderTargetView_Release(oldRtvs[i])")
        self.assertLess(snapshot, recreate)
        self.assertLess(recreate, rebind)
        self.assertLess(rebind, release)

    def test_om_snapshot_uses_nonoverlapping_uav_suffix(self) -> None:
        rotate = VIEW[VIEW.index("tritonRotateResourceViews(") :]
        rtv_snapshot = rotate.index("OMGetRenderTargets(")
        rtv_count = rotate.index("boundRtvCount = i + 1u;")
        uav_snapshot = rotate.index(
            "OMGetRenderTargetsAndUnorderedAccessViews("
        )
        self.assertLess(rtv_snapshot, rtv_count)
        self.assertLess(rtv_count, uav_snapshot)
        self.assertIn(
            "pD->pCtx1, 0, NULL, NULL, boundRtvCount,",
            rotate,
        )
        self.assertIn(
            "D3D11_1_UAV_SLOT_COUNT - boundRtvCount,",
            rotate,
        )
        self.assertIn("&oldOmUavs[boundRtvCount]", rotate)
        self.assertNotIn(
            "D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtvs,\n"
            "            &oldDsv, 0, D3D11_1_UAV_SLOT_COUNT, oldOmUavs",
            rotate,
        )


if __name__ == "__main__":
    unittest.main()
