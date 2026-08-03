import unittest
from unittest.mock import patch

from auroradbg.config import Config


class ConfigTests(unittest.TestCase):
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
