# Copyright (c) 2026 Aurora Silicon

import struct
import unittest
import zlib
from types import SimpleNamespace

from auroradbg.wireless_handoff import install


class FakeHelper:
    RESERVATION_SIZE = 0x10000
    DESCRIPTOR_OFFSET = 0xC000
    DESCRIPTOR_SIZE = 96
    DESCRIPTOR_FORMAT = "<IHHIHHQQQQQQQQIIII"
    SIGNATURE = 0x3248574E
    VERSION = 2
    FLAG_INSTALLED = 1
    SID = 1
    PAGE_SHIFT = 14
    DART_BASE = 0x594000000

    @staticmethod
    def boot_args_view(boot_args, name):
        return {"name": name, "value": boot_args.value}

    @staticmethod
    def derive_agreed_reservation(m1n1_view, mu_view):
        if m1n1_view["value"] != mu_view["value"]:
            raise RuntimeError("boot args disagree")
        return {
            "base": 0x103FFFF0000,
            "size": 0x10000,
            "physical_memory_top": 0x10400000000,
            "guest_memory_top": 0x103DB29C000,
            "l1_physical": 0x103FFFF0000,
            "msi_l2_physical": 0x103FFFF4000,
            "descriptor_physical": 0x103FFFFC000,
        }


def descriptor_bytes(*, corrupt_signature=False):
    agreed = FakeHelper.derive_agreed_reservation(
        {"value": 1}, {"value": 1}
    )
    raw = bytearray(FakeHelper.RESERVATION_SIZE)
    l1_crc = zlib.crc32(raw[:0x4000]) & 0xFFFFFFFF
    msi_crc = zlib.crc32(raw[0x4000:0x8000]) & 0xFFFFFFFF
    fields = [
        0 if corrupt_signature else FakeHelper.SIGNATURE,
        FakeHelper.VERSION,
        FakeHelper.DESCRIPTOR_SIZE,
        FakeHelper.FLAG_INSTALLED,
        FakeHelper.SID,
        FakeHelper.PAGE_SHIFT,
        agreed["base"],
        agreed["size"],
        agreed["guest_memory_top"],
        agreed["physical_memory_top"],
        FakeHelper.DART_BASE,
        agreed["l1_physical"],
        agreed["msi_l2_physical"],
        agreed["descriptor_physical"],
        l1_crc,
        msi_crc,
        0,
        0,
    ]
    struct.pack_into(
        FakeHelper.DESCRIPTOR_FORMAT,
        raw,
        FakeHelper.DESCRIPTOR_OFFSET,
        *fields,
    )
    descriptor = bytearray(raw[0xC000:0xC060])
    struct.pack_into("<I", descriptor, 88, 0)
    fields[-2] = zlib.crc32(descriptor) & 0xFFFFFFFF
    struct.pack_into(
        FakeHelper.DESCRIPTOR_FORMAT,
        raw,
        FakeHelper.DESCRIPTOR_OFFSET,
        *fields,
    )
    return bytes(raw)


class FakeInterface:
    def __init__(self, raw):
        self.raw = raw

    def readmem(self, base, size):
        self.last_read = (base, size)
        return self.raw


class FakeProxy:
    def __init__(self, *, pcie_status=0, handoff_status=0, raw=None):
        self.pcie_status = pcie_status
        self.handoff_status = handoff_status
        self.calls = []
        self.iface = FakeInterface(raw or descriptor_bytes())

    def pcie_wireless_init(self):
        self.calls.append(("pcie",))
        return self.pcie_status

    def wireless_handoff_init(self, base, size):
        self.calls.append(("handoff", base, size))
        return self.handoff_status


def fake_hv(proxy):
    return SimpleNamespace(
        p=proxy,
        u=SimpleNamespace(ba=SimpleNamespace(value=1)),
        tba=SimpleNamespace(value=1),
    )


class WirelessHandoffTests(unittest.TestCase):
    def test_disabled_touches_no_hardware(self):
        proxy = FakeProxy()
        self.assertIsNone(
            install(
                fake_hv(proxy),
                environment={"AURORADBG_WIRELESS": "0"},
                helper=FakeHelper,
            )
        )
        self.assertEqual(proxy.calls, [])

    def test_invalid_flag_fails_before_hardware(self):
        proxy = FakeProxy()
        with self.assertRaisesRegex(RuntimeError, "must be 0 or 1"):
            install(
                fake_hv(proxy),
                environment={"AURORADBG_WIRELESS": "yes"},
                helper=FakeHelper,
            )
        self.assertEqual(proxy.calls, [])

    def test_exact_post_hv_order_and_arguments(self):
        proxy = FakeProxy()
        state = install(
            fake_hv(proxy),
            environment={"AURORADBG_WIRELESS": "1"},
            helper=FakeHelper,
        )
        self.assertEqual(
            proxy.calls,
            [("pcie",), ("handoff", 0x103FFFF0000, 0x10000)],
        )
        self.assertEqual(state.reservation_base, 0x103FFFF0000)

    def test_pcie_failure_prevents_handoff(self):
        proxy = FakeProxy(pcie_status=-1)
        with self.assertRaisesRegex(RuntimeError, "PCIe bring-up failed"):
            install(
                fake_hv(proxy),
                environment={"AURORADBG_WIRELESS": "1"},
                helper=FakeHelper,
            )
        self.assertEqual(proxy.calls, [("pcie",)])

    def test_descriptor_failure_blocks_mu(self):
        proxy = FakeProxy(raw=descriptor_bytes(corrupt_signature=True))
        with self.assertRaisesRegex(RuntimeError, "descriptor mismatch"):
            install(
                fake_hv(proxy),
                environment={"AURORADBG_WIRELESS": "1"},
                helper=FakeHelper,
            )


if __name__ == "__main__":
    unittest.main()
