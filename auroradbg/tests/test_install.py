# Copyright (c) 2026 Aurora Silicon

import unittest
from unittest.mock import patch

from auroradbg.config import Config
from auroradbg.install import ServiceInstaller


class ServiceInstallerTests(unittest.TestCase):
    def test_reinstall_refuses_to_terminate_an_active_boot(self):
        with patch("auroradbg.client.Client") as client:
            client.return_value.request.return_value = {"state": "running", "outcome": "windows"}
            with self.assertRaisesRegex(RuntimeError, "active running boot"):
                ServiceInstaller(Config.defaults()).install()


if __name__ == "__main__":
    unittest.main()
