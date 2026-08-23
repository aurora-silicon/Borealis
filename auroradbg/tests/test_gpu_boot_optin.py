# Copyright (c) 2026 Aurora Silicon

import os
import unittest
from unittest.mock import patch

from auroradbg.boot import BootManager
from auroradbg.config import Config


class Dummy:
    def __getattr__(self, _name):
        def call(*_args, **_kwargs):
            return None
        return call


def _manager() -> BootManager:
    return BootManager(Config.defaults(), Dummy(), Dummy())


class GpuInitdataBootOptInTests(unittest.TestCase):
    def test_explicit_opt_in_reaches_child_environment(self) -> None:
        env = _manager()._environment(
            "internal-storage", gpu_initdata=True
        )

        self.assertEqual(env["AURORADBG_GPU_INITDATA"], "1")

    def test_daemon_environment_cannot_arm_gpu_initdata(self) -> None:
        with patch.dict(os.environ, {"AURORADBG_GPU_INITDATA": "1"}):
            env = _manager()._environment("internal-storage")

        self.assertEqual(env["AURORADBG_GPU_INITDATA"], "0")

    def test_managed_boot_disables_gpu_mmio_tracing(self) -> None:
        with patch.dict(os.environ, {"AURORADBG_GPU_MMIO_TRACE": "1"}):
            env = _manager()._environment(
                "internal-storage", gpu_initdata=True
            )

        self.assertEqual(env["AURORADBG_GPU_MMIO_TRACE"], "0")

    def test_gpu_noacpi_recovery_profile_refuses_initdata(self) -> None:
        with self.assertRaisesRegex(ValueError, "withholds"):
            _manager()._environment(
                "internal-storage-gpu-noacpi", gpu_initdata=True
            )


if __name__ == "__main__":
    unittest.main()
