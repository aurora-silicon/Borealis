#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Host contracts for Honeykrisp's fallible geometry-heap allocation."""

from __future__ import annotations

import pathlib
import re
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH = ROOT / "patches" / "0081-propagate-geometry-heap-allocation-failures.patch"
BUILD = ROOT / "build-windows.sh"


class GeometryHeapContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.patch = PATCH.read_text(encoding="utf-8")
        cls.build = BUILD.read_text(encoding="utf-8")

    def test_failed_initialization_is_retryable(self) -> None:
        self.assertIn("simple_mtx_t heap_lock", self.patch)
        self.assertNotRegex(self.patch, r"^\+.*util_call_once_data",)
        self.assertRegex(
            self.patch,
            re.compile(
                r"if \(unlikely\(heap == NULL\)\) \{.*?"
                r"simple_mtx_unlock\(&dev->heap_lock\);.*?"
                r"VK_ERROR_OUT_OF_DEVICE_MEMORY.*?return 0;",
                re.DOTALL,
            ),
        )
        self.assertIn("dev->heap = heap;", self.patch)

    def test_failed_heap_is_never_dereferenced_or_submitted(self) -> None:
        self.assertGreaterEqual(self.patch.count("if (unlikely(heap == 0))"), 4)
        self.assertIn("if (unlikely(hk_heap(cmd) == 0))", self.patch)
        self.assertGreaterEqual(
            self.patch.count("vk_command_buffer_get_record_result(&cmd->vk)"),
            5,
        )
        self.assertNotRegex(self.patch, r"^\+.*\.heap = hk_heap\(cmd\)",)

    def test_large_command_pool_allocation_fails_closed(self) -> None:
        self.assertRegex(
            self.patch,
            re.compile(
                r"agx_bo_create\(&dev->dev, size, flags, 0, "
                r'"Large pool allocation"\);.*?'
                r"if \(unlikely\(bo == NULL\)\).*?"
                r"VK_ERROR_OUT_OF_DEVICE_MEMORY.*?"
                r"return \(struct agx_ptr\)\{0\};",
                re.DOTALL,
            ),
        )
        self.assertIn("agx_bo_unreference(&dev->dev, bo);", self.patch)
        self.assertIn("VK_ERROR_MEMORY_MAP_FAILED", self.patch)

    def test_heap_bounds_accept_exact_fit(self) -> None:
        def overflow(size: int, offset: int, allocation: int) -> bool:
            return allocation > size or offset > size - allocation

        self.assertFalse(overflow(128, 0, 128))
        self.assertFalse(overflow(128, 64, 64))
        self.assertTrue(overflow(128, 65, 64))
        self.assertTrue(overflow(128, 0, 129))
        self.assertIn(
            "size_B > heap->size || offs > heap->size - size_B", self.patch
        )
        self.assertNotRegex(self.patch, r"^\+.*heap->bottom >= heap->size",)

    def test_shipping_build_preserves_patch_order(self) -> None:
        p80 = self.build.index("0080-use-synchronous-VA-fence-wait.patch")
        p81 = self.build.index(
            "0081-propagate-geometry-heap-allocation-failures.patch"
        )
        p82 = self.build.index("0082-compile-gate-Windows-forensics.patch")
        p83 = self.build.index("0083-cache-submit-readset-membership.patch")
        p84 = self.build.index("0084-fix-empty-submit-sync-transfer.patch")
        bridge = self.build.index('"$port/bridge/apply-bridge.sh"')
        self.assertLess(p80, p81)
        self.assertLess(p81, p82)
        self.assertLess(p82, bridge)
        self.assertLess(bridge, p83)
        self.assertLess(p83, p84)
        self.assertIn("0030 through 0088", self.build)


if __name__ == "__main__":
    unittest.main()
