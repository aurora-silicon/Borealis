import pathlib
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH = (ROOT / "gpu/honeykrisp-port/patches/0034-return-device-open-errors.patch").read_text()
BUILD = (ROOT / "gpu/honeykrisp-port/build-windows.sh").read_text()


class HoneykrispDeviceOpenContractTests(unittest.TestCase):
    def test_production_build_applies_device_open_hardening_last(self):
        p33 = BUILD.index("0033-fix-promoted-texture-state.patch")
        p34 = BUILD.index("0034-return-device-open-errors.patch")
        self.assertLess(p33, p34)

    def test_provider_failures_return_instead_of_aborting(self):
        params = PATCH.index("params_size = dev->ops.get_params")
        vm_create = PATCH.index("DRM_IOCTL_ASAHI_VM_CREATE failed")
        self.assertIn('-      assert(0);', PATCH[params:vm_create])
        self.assertIn('-      assert(0);', PATCH[vm_create:])
        self.assertNotIn('+      assert(0);', PATCH)
        self.assertIn('+      return false;', PATCH[params:vm_create])
        self.assertIn('       return false;', PATCH[vm_create:])

    def test_partial_local_state_is_initialized_only_after_vm_exists(self):
        removed_decode = PATCH.index("-   dev->agxdecode =")
        vm_create = PATCH.index("int ret = dev->ops.simple_ioctl")
        added_decode = PATCH.index("+   dev->agxdecode =")
        self.assertLess(removed_decode, vm_create)
        self.assertLess(vm_create, added_decode)
        for token in (
            "+   util_sparse_array_init(&dev->bo_map",
            "+   simple_mtx_init(&dev->bo_map_lock",
            "+   simple_mtx_init(&dev->bo_cache.lock",
        ):
            self.assertGreater(PATCH.index(token), vm_create)


if __name__ == "__main__":
    unittest.main()
