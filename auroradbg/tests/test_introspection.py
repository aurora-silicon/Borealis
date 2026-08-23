# Copyright (c) 2026 Aurora Silicon

import unittest

from auroradbg.introspection import invoke, method_catalog
from auroradbg.config import Config
from auroradbg.m1n1 import M1N1Manager


class Subject:
    def add(self, left, right=1):
        """Add two values."""
        return left + right

    def _private(self):
        return False


class IntrospectionTests(unittest.TestCase):
    def test_catalog_and_invoke(self):
        subject = Subject()
        catalog = method_catalog({"s": subject})
        self.assertEqual([entry["name"] for entry in catalog["s"]], ["add"])
        self.assertEqual(invoke({"s": subject}, "s", "add", [2], {"right": 3}), 5)

    def test_private_calls_are_rejected(self):
        with self.assertRaises(ValueError):
            invoke({"s": Subject()}, "s", "_private", [], {})

    def test_m1n1_catalog_is_available_without_opening_hardware(self):
        catalog = M1N1Manager(Config.defaults()).methods()
        self.assertIn("read32", {entry["name"] for entry in catalog["p"]})
        self.assertIn("readmem", {entry["name"] for entry in catalog["iface"]})


if __name__ == "__main__":
    unittest.main()
