# Copyright (c) 2026 Aurora Silicon

import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock

from auroradbg.client import Client
from auroradbg.config import Config
from auroradbg.errors import RpcError


class ClientReloadTests(unittest.TestCase):
    def test_boot_rpc_retries_once_after_daemon_reload_signal(self):
        with tempfile.TemporaryDirectory() as directory:
            config = Config.defaults()
            config.socket = Path(directory) / "auroradbg.sock"
            client = Client(config)
            client._request_once = Mock(side_effect=[
                RpcError("DaemonReloadRequired", "reloading"),
                {"started": True},
            ])
            client._wait_for_daemon_reload = Mock()

            result = client.request("boot.run", {"configuration": "test"})

            self.assertEqual(result, {"started": True})
            self.assertEqual(client._request_once.call_count, 2)
            client._wait_for_daemon_reload.assert_called_once_with()

    def test_reload_signal_is_not_retried_twice(self):
        config = Config.defaults()
        client = Client(config)
        client._request_once = Mock(side_effect=RpcError(
            "DaemonReloadRequired", "still stale"
        ))
        client._wait_for_daemon_reload = Mock()

        with self.assertRaises(RpcError):
            client.request("boot.run")

        self.assertEqual(client._request_once.call_count, 2)


if __name__ == "__main__":
    unittest.main()
