import struct
import unittest

from auroradbg.windows_storage import (
    HCCPARAMS1_MAX_PSA_MASK,
    HCCPARAMS1_OFFSET,
    UASP_BRANCH_RVAS,
    UASP_FIND_ADAPTER_RVA,
    UASP_FIND_ADAPTER_SHA256,
    UASP_FIND_ADAPTER_SIZE,
    UASP_HVCALL_ID,
    UASP_REPLACEMENT,
    STORPORT_ORIGINAL,
    STORPORT_REPLACEMENT,
    WindowsStorageHandoff,
    XHCI_CONTROLLERS,
    XHCI_STREAM_GUARD_LABELS,
    _canonical_uasp_hash,
)


class FakeProxy:
    def __init__(self):
        self.values = {}

    def read32(self, address):
        return self.values.get(address, 0x0238FFCD)


class FakeAdtNode:
    def __init__(self, pipehandler):
        self.pipehandler = pipehandler

    def get_reg(self, index):
        if index != 3:
            raise IndexError(index)
        return self.pipehandler, 0x1000


class FakeHv:
    def __init__(self):
        self.p = FakeProxy()
        self.hooks = []
        self.hvcall_handlers = {}
        self.shell_locals = {}
        self.handle_msr = lambda ctx, iss=None: (ctx, iss)
        self.adt = {
            "/arm-io/usb-drd1": FakeAdtNode(0x11100000),
            "/arm-io/usb-drd2": FakeAdtNode(0x22200000),
        }

    def map_hook(self, address, size, **kwargs):
        self.hooks.append((address, size, kwargs))


class WindowsStorageTests(unittest.TestCase):
    def test_install_hooks_only_boot_storage_controller(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        state = handoff.install()

        self.assertEqual(
            state.hooks,
            [
                guest + HCCPARAMS1_OFFSET
                for label, guest, _ in XHCI_CONTROLLERS
                if label in XHCI_STREAM_GUARD_LABELS
            ],
        )

    def test_public_status_is_json_friendly_and_read_only(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.hooks.append(0x10)
        handoff.state.reported.add("right")

        status = handoff.status()
        status["hooks"].append(0x20)
        status["reported"].append("left")

        self.assertEqual(handoff.state.hooks, [0x10])
        self.assertEqual(handoff.state.reported, {"right"})

    def test_public_module_validates_and_copies_result(self):
        handoff = WindowsStorageHandoff(FakeHv())
        source = {"name": "storport.sys", "base": 0x1000, "size": 0x2000}
        handoff._find_module = lambda name: source if name in (
            "storport.sys", "UASPStor.sys"
        ) else None

        found = handoff.module(" storport.sys ")
        found["base"] = 0

        self.assertEqual(source["base"], 0x1000)
        self.assertIsNone(handoff.module("missing.sys"))
        with self.assertRaisesRegex(ValueError, "non-empty"):
            handoff.module("  ")

        source["name"] = "UASPStor.sys"
        self.assertEqual(handoff.uasp_module()["name"], "UASPStor.sys")

    def test_controller_snapshot_is_read_only_and_decodes_right_port(self):
        hv = FakeHv()
        physical = XHCI_CONTROLLERS[1][2]
        hv.p.values.update({
            physical: 0x01100020,
            physical + 0x04: 0x02000420,
            physical + 0x18: 0x1000,
            physical + 0x20: 0x1,
            physical + 0x24: 0x4,
            physical + 0x420: 0x00000C03,
            physical + 0x430: 0,
            physical + 0xC118: 0x11,
            physical + 0xC120: 0x55330001,
            physical + 0xC130: 0x55667788,
            physical + 0xC134: 0x11223344,
            physical + 0xC200: 1 << 6,
            physical + 0xC2C0: 1 << 17,
            0x22200000 + 0x0C: 0x08,
        })

        report = WindowsStorageHandoff(hv).controller("xhc2")

        self.assertEqual(report["name"], "XHC2")
        self.assertTrue(report["ports"][0]["connected"])
        self.assertTrue(report["ports"][0]["enabled"])
        self.assertEqual(report["ports"][0]["speed"], 3)
        self.assertEqual(report["ports"][0]["speed_name"], "high-speed-usb2")
        self.assertEqual(report["ports"][0]["transport"], "usb2")
        self.assertEqual(report["negotiated_links"], [{
            "port": 1,
            "speed": "high-speed-usb2",
            "transport": "usb2",
        }])
        self.assertEqual(report["gbuserraddr"], 0x1122334455667788)
        self.assertTrue(report["dwc3_identity_ok"])
        self.assertTrue(report["xhci_host_system_error"])
        self.assertTrue(report["dwc3_bus_error_address_valid"])
        self.assertTrue(report["usb2_phy_suspended"])
        self.assertTrue(report["usb3_phy_suspended"])
        self.assertFalse(report["usb2_phy_soft_reset"])
        self.assertFalse(report["usb3_phy_soft_reset"])
        self.assertEqual(report["pipehandler"], 0x22200000)
        self.assertEqual(report["pipe_mux_ctrl"], 0x08)
        self.assertEqual(report["pipe_backend"], "usb3")
        self.assertIsNone(report["classification"])

    def test_boot_controller_dma_fabric_error_is_classified(self):
        hv = FakeHv()
        physical = XHCI_CONTROLLERS[0][2]
        hv.p.values.update({
            physical: 0x01100020,
            physical + 0x04: 0x02000420,
            physical + 0x24: 0x4,
            physical + 0xC118: 0x10,
        })

        report = WindowsStorageHandoff(hv).controller("xhc1")

        self.assertEqual(report["classification"], "boot-controller-dma-fabric-error")

    def test_hccparams_masks_static_streams_after_full64_guard(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.uasp = {"armed": True}
        handoff.state.storport = {"armed": True}

        value = handoff._read_hccparams1(
            XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
            0,
            32,
            label=XHCI_CONTROLLERS[0][0],
            physical=XHCI_CONTROLLERS[0][2],
        )

        self.assertEqual(value, 0x0238FFCD & ~HCCPARAMS1_MAX_PSA_MASK)

    def test_missing_uasp_fails_closed_at_capability_read(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.storport = {"armed": True}
        handoff._find_module = lambda name: None

        with self.assertRaisesRegex(RuntimeError, "missed the pre-enumeration"):
            handoff._read_hccparams1(
                XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
                0,
                32,
                label=XHCI_CONTROLLERS[0][0],
                physical=XHCI_CONTROLLERS[0][2],
            )

    def test_canonical_hash_accepts_direct_bl_and_winpe_blr(self):
        function = bytearray(UASP_FIND_ADAPTER_SIZE)
        for index, rva in enumerate(UASP_BRANCH_RVAS):
            offset = rva - UASP_FIND_ADAPTER_RVA
            word = 0xD63F0100 if index == 0 else 0x94000000 | index
            struct.pack_into("<I", function, offset, word)
        first = _canonical_uasp_hash(bytes(function))
        for rva in UASP_BRANCH_RVAS:
            struct.pack_into(
                "<I", function, rva - UASP_FIND_ADAPTER_RVA, 0x94000000
            )
        self.assertEqual(first, _canonical_uasp_hash(bytes(function)))

    def test_patch_is_register_preserving_hvcall_pair(self):
        mov, brk = struct.unpack("<2I", UASP_REPLACEMENT)
        self.assertEqual((mov >> 5) & 0xFFFF, UASP_HVCALL_ID)
        self.assertEqual(brk & 0xFFE0001F, 0xD4200000)
        self.assertEqual(len(UASP_FIND_ADAPTER_SHA256), 64)

    def test_storport_patch_takes_existing_null_fallback(self):
        self.assertEqual(STORPORT_ORIGINAL, bytes.fromhex("681240f9280300b4"))
        self.assertEqual(STORPORT_REPLACEMENT, bytes.fromhex("7f1200f919000014"))

    def test_hccparams_fails_if_early_storport_checkpoint_missed(self):
        hv = FakeHv()
        handoff = WindowsStorageHandoff(hv)
        handoff.state.uasp = {"armed": True}

        with self.assertRaisesRegex(RuntimeError, "pre-adapter checkpoint"):
            handoff._read_hccparams1(
                XHCI_CONTROLLERS[0][1] + HCCPARAMS1_OFFSET,
                0,
                32,
                label=XHCI_CONTROLLERS[0][0],
                physical=XHCI_CONTROLLERS[0][2],
            )


if __name__ == "__main__":
    unittest.main()
