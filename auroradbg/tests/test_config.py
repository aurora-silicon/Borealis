import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from auroradbg.config import Config, _workspace_from_source


class ConfigTests(unittest.TestCase):
    def test_workspace_discovery_survives_nested_project_and_symlink_layout(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            (workspace / "m1n1").mkdir()
            (workspace / "mu").mkdir()
            source = workspace / "AuroraSilicon/auroradbg/src/auroradbg/config.py"
            source.parent.mkdir(parents=True)
            source.touch()
            (workspace / "AuroraSilicon/targets").mkdir()
            self.assertEqual(_workspace_from_source(source), workspace.resolve())

    def test_daemon_adopts_pair_that_appears_after_startup(self):
        config = Config.defaults()
        config.proxy_device = "/dev/cu.auroradbg-proxy-unresolved"
        config.vuart_device = "/dev/cu.auroradbg-vuart-unresolved"

        with patch(
            "auroradbg.config._discover_serial_pair",
            return_value=("/dev/cu.usbmodemTARGET1", "/dev/cu.usbmodemTARGET3"),
        ):
            self.assertTrue(config.refresh_unresolved_serial_pair())

        self.assertEqual(config.proxy_device, "/dev/cu.usbmodemTARGET1")
        self.assertEqual(config.vuart_device, "/dev/cu.usbmodemTARGET3")

    def test_explicit_pair_is_never_replaced(self):
        config = Config.defaults()
        config.proxy_device = "/dev/cu.explicit-proxy"
        config.vuart_device = "/dev/cu.explicit-vuart"

        with patch("auroradbg.config._discover_serial_pair") as discover:
            self.assertFalse(config.refresh_unresolved_serial_pair())
        discover.assert_not_called()


if __name__ == "__main__":
    unittest.main()
