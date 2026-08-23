# Copyright (c) 2026 Aurora Silicon

import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from auroradbg.config import Config, _read_local_env, _workspace_from_source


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

    def test_workspace_env_supplies_explicit_target(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            (workspace / ".env").write_text(
                "UNRELATED_SECRET=ignored\nAURORADBG_TARGET=machine-a\n",
                encoding="utf-8",
            )
            with patch.dict("os.environ", {}, clear=True):
                config = Config.defaults(workspace=workspace)
        self.assertEqual(config.target, "machine-a")
        self.assertEqual(config.ssh_host, "machine-a")

    def test_process_environment_overrides_workspace_env(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            (workspace / ".env").write_text(
                "AURORADBG_TARGET=local-target\n", encoding="utf-8"
            )
            with patch.dict(
                "os.environ", {"AURORADBG_TARGET": "process-target"}, clear=True
            ):
                config = Config.defaults(workspace=workspace)
        self.assertEqual(config.target, "process-target")

    def test_config_file_target_works_without_environment_default(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            config_path = workspace / "config.toml"
            config_path.write_text(
                f'[auroradbg]\nworkspace = "{workspace}"\ntarget = "configured-target"\n',
                encoding="utf-8",
            )
            with patch.dict("os.environ", {}, clear=True):
                config = Config.load(config_path)
        self.assertEqual(config.target, "configured-target")

    def test_missing_target_is_rejected_with_available_targets(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            target = workspace / "AuroraSilicon" / "targets" / "machine-a"
            target.mkdir(parents=True)
            (target / "target.json").write_text("{}", encoding="utf-8")
            with patch.dict("os.environ", {}, clear=True):
                with self.assertRaisesRegex(
                    ValueError, "Aurora target is not configured.*machine-a"
                ):
                    Config.defaults(workspace=workspace)

    def test_local_env_reader_ignores_unrelated_values(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / ".env"
            path.write_text(
                "SECRET=value\nexport AURORADBG_TARGET='machine-a'\n",
                encoding="utf-8",
            )
            self.assertEqual(_read_local_env(path), {"AURORADBG_TARGET": "machine-a"})


if __name__ == "__main__":
    unittest.main()
