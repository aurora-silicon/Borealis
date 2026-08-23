#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

import importlib.util
import pathlib
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[3]
VALIDATOR = ROOT / "drivers/AppleXhciAffinity/validate-package.py"
spec = importlib.util.spec_from_file_location("xhci_affinity_validator", VALIDATOR)
validator = importlib.util.module_from_spec(spec)
assert spec.loader is not None
spec.loader.exec_module(validator)


class XhciAffinityPackageTests(unittest.TestCase):
    def test_tracked_package_is_inf_only_and_all_processor(self):
        with tempfile.TemporaryDirectory() as temporary:
            package = pathlib.Path(temporary)
            inf = package / "AppleXhciAffinity.inf"
            cdf = package / "AppleXhciAffinity.cdf"
            inf.write_text(
                (ROOT / "drivers/AppleXhciAffinity/AppleXhciAffinity.inx")
                .read_text()
                .replace("$ARCH$", "ARM64")
            )
            cdf.write_bytes(
                (ROOT / "drivers/AppleXhciAffinity/AppleXhciAffinity.cdf")
                .read_bytes()
            )
            result = validator.validate(inf, cdf, package)
            self.assertEqual(result["device_policy"], 3)
            self.assertEqual(result["binary_payloads"], [])


if __name__ == "__main__":
    unittest.main()
