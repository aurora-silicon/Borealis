#!/usr/bin/env python3
"""Static contract for process-global Honeykrisp D3DKMT VA reservations."""

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "gpu/honeykrisp-port/patches/0044-share-D3DKMT-GPUVA-reservations.patch"
BUILD = ROOT / "gpu/honeykrisp-port/build-windows.sh"


class HoneykrispGpuVaLeaseContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.patch = PATCH.read_text(encoding="utf-8")
        cls.build = BUILD.read_text(encoding="utf-8")

    def test_build_applies_patch_after_64k_contract(self):
        old = self.build.index("0043-use-64K-D3DKMT-allocation-pages.patch")
        new = self.build.index("0044-share-D3DKMT-GPUVA-reservations.patch")
        self.assertLess(old, new)
        self.assertIn("0030 through 0044", self.build)

    def test_lease_is_adapter_keyed_and_exclusive(self):
        self.assertIn("struct agx_kmt_luid luid;", self.patch)
        self.assertIn("static SRWLOCK agx_d3dkmt_va_lease_lock", self.patch)
        self.assertIn("d3dkmt_luid_equal((*link)->luid, ws->luid)", self.patch)
        self.assertIn("AcquireSRWLockExclusive(&agx_d3dkmt_va_lease_lock)", self.patch)
        self.assertIn("ReleaseSRWLockExclusive(&agx_d3dkmt_va_lease_lock)", self.patch)

    def test_references_wrap_fixed_reservations(self):
        self.assertIn("lease->references++;", self.patch)
        self.assertIn("lease->references--;", self.patch)
        self.assertIn("d3dkmt_acquire_va_lease(ws, ranges, n)", self.patch)
        self.assertIn("d3dkmt_release_va_lease(ws);", self.patch)
        self.assertNotIn("+      ws->fns.FreeGpuVirtualAddress(&fva);", self.patch)

    def test_partial_release_is_retained_and_repaired(self):
        self.assertIn("uint32_t reserved_mask;", self.patch)
        self.assertIn("if ((lease->reserved_mask & bit) != 0)", self.patch)
        self.assertIn("lease->reserved_mask |= bit;", self.patch)
        self.assertIn("lease->reserved_mask &= ~bit;", self.patch)
        self.assertIn("if (lease->reserved_mask == 0)", self.patch)
        self.assertIn("references==0 means a prior final release", self.patch)

    def test_reference_published_only_after_all_ranges(self):
        reserve = self.patch.index("d3dkmt_reserve(ws, ranges[i].base")
        publish = self.patch.index("lease->references = 1;")
        rollback = self.patch.index("rollback:")
        self.assertLess(reserve, publish)
        self.assertLess(publish, rollback)
        self.assertIn("saved_errno = errno;", self.patch)
        self.assertIn("errno = saved_errno;", self.patch)


if __name__ == "__main__":
    unittest.main()
