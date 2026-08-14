from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers" / "AppleMtpHid" / "AppleMtpHidDriver.c"


class J813MtpInterruptDrainContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = DRIVER.read_text()
        isr_start = cls.source.index("\nAppleMtpEvtInterruptIsr(")
        dpc_start = cls.source.index("\nAppleMtpEvtInterruptDpc(", isr_start)
        next_function = cls.source.index(
            "\nstatic void\nAppleMtpCompletePrecisionFeature(", dpc_start
        )
        cls.isr = re.sub(
            r"/\*.*?\*/", "", cls.source[isr_start:dpc_start], flags=re.S
        )
        cls.dpc = re.sub(
            r"/\*.*?\*/", "", cls.source[dpc_start:next_function], flags=re.S
        )

    def test_isr_masks_level_rx_before_ack_and_defer(self):
        mask_read = self.isr.index("APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET")
        mask_write = self.isr.index(
            "APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, flags & ~rxBit", mask_read
        )
        ack = self.isr.index("APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, rxBit")
        defer = self.isr.index("WdfInterruptQueueDpcForIsr(Interrupt)")

        self.assertLess(mask_read, mask_write)
        self.assertLess(mask_write, ack)
        self.assertLess(ack, defer)
        self.assertNotIn("AppleMtpPushRxByte", self.isr)

    def test_dpc_drains_before_reenabling_level_rx(self):
        count = self.dpc.index("APPLE_DOCKCHANNEL_DATA_RX_COUNT")
        drain32 = self.dpc.index("APPLE_DOCKCHANNEL_DATA_RX32", count)
        drain8 = self.dpc.index("APPLE_DOCKCHANNEL_DATA_RX8", drain32)
        threshold = self.dpc.index(
            "APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U", drain8
        )
        active = self.dpc.index(
            "InterlockedCompareExchange(&context->Active, 1, 1) != 0",
            threshold,
        )
        unmask = self.dpc.index(
            "APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask | rxBit", active
        )

        self.assertLess(count, drain32)
        self.assertLess(drain32, drain8)
        self.assertLess(drain8, threshold)
        self.assertLess(threshold, active)
        self.assertLess(active, unmask)


if __name__ == "__main__":
    unittest.main()
