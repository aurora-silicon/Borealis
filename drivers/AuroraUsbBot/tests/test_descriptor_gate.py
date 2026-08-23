# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

from __future__ import annotations

import importlib.util
import pathlib
import struct
import sys
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "aurora_usb_bot_descriptor_gate", ROOT / "validate-usb-bot-descriptors.py"
)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


def device_descriptor(vendor: int = 0x310E, product: int = 0x3930) -> bytes:
    return struct.pack(
        "<BBHBBBBHHHBBBB",
        18,
        1,
        0x0320,
        0,
        0,
        0,
        9,
        vendor,
        product,
        0x0100,
        1,
        2,
        3,
        1,
    )


def interface(number: int, alternate: int, endpoints: int, protocol: int) -> bytes:
    return bytes((9, 4, number, alternate, endpoints, 8, 6, protocol, 0))


def endpoint(address: int, attributes: int = 2) -> bytes:
    return struct.pack("<BBBBHB", 7, 5, address, attributes, 1024, 0)


def configuration(*descriptors: bytes, interface_count: int = 1) -> bytes:
    total = 9 + sum(len(descriptor) for descriptor in descriptors)
    header = struct.pack("<BBHBBBBB", 9, 2, total, interface_count, 1, 0, 0x80, 0)
    return header + b"".join(descriptors)


class DescriptorGateTests(unittest.TestCase):
    def test_accepts_real_bot_alternate(self) -> None:
        config = configuration(
            interface(0, 0, 2, 0x50), endpoint(0x01), endpoint(0x82)
        )
        result = MODULE.validate(device_descriptor(), config)
        self.assertEqual(result["gate"], "pass")
        self.assertEqual(result["bot_alternates"][0]["bulk_in"], [0x82])
        self.assertEqual(result["bot_alternates"][0]["bulk_out"], [0x01])

    def test_accepts_bot_and_uas_alternates(self) -> None:
        config = configuration(
            interface(0, 0, 2, 0x50),
            endpoint(0x01),
            endpoint(0x82),
            interface(0, 1, 4, 0x62),
            endpoint(0x01),
            endpoint(0x82),
            endpoint(0x03),
            endpoint(0x84),
        )
        result = MODULE.validate(device_descriptor(), config)
        self.assertEqual(len(result["bot_alternates"]), 1)
        self.assertEqual(len(result["all_interfaces"]), 2)

    def test_rejects_uas_only_configuration(self) -> None:
        config = configuration(
            interface(0, 0, 4, 0x62),
            endpoint(0x01),
            endpoint(0x82),
            endpoint(0x03),
            endpoint(0x84),
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "UAS-only"):
            MODULE.validate(device_descriptor(), config)

    def test_rejects_protocol_claim_without_bulk_pair(self) -> None:
        config = configuration(interface(0, 0, 1, 0x50), endpoint(0x82))
        with self.assertRaisesRegex(MODULE.DescriptorError, "first interface"):
            MODULE.validate(device_descriptor(), config)

    def test_rejects_bot_only_in_later_alternate(self) -> None:
        config = configuration(
            interface(0, 0, 4, 0x62),
            endpoint(0x01),
            endpoint(0x82),
            endpoint(0x03),
            endpoint(0x84),
            interface(0, 1, 2, 0x50),
            endpoint(0x01),
            endpoint(0x82),
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "first interface"):
            MODULE.validate(device_descriptor(), config)

    def test_rejects_interface_count_mismatch(self) -> None:
        config = configuration(
            interface(0, 0, 2, 0x50),
            endpoint(0x01),
            endpoint(0x82),
            interface_count=2,
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "bNumInterfaces mismatch"):
            MODULE.validate(device_descriptor(), config)

    def test_rejects_wrong_exact_device(self) -> None:
        config = configuration(
            interface(0, 0, 2, 0x50), endpoint(0x01), endpoint(0x82)
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "wrong USB device"):
            MODULE.validate(device_descriptor(vendor=0x1234), config)

    def test_rejects_trailing_configuration_bytes(self) -> None:
        config = configuration(
            interface(0, 0, 2, 0x50), endpoint(0x01), endpoint(0x82)
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "exactly wTotalLength"):
            MODULE.validate(device_descriptor(), config + b"\0")

    def test_rejects_endpoint_count_mismatch(self) -> None:
        config = configuration(
            interface(0, 0, 3, 0x50), endpoint(0x01), endpoint(0x82)
        )
        with self.assertRaisesRegex(MODULE.DescriptorError, "endpoint-count mismatch"):
            MODULE.validate(device_descriptor(), config)


if __name__ == "__main__":
    unittest.main()
