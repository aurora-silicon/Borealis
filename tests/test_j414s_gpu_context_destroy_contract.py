#!/usr/bin/env python3
"""Pin firmware context retirement ahead of QueueMemory release."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
CMDSTREAM = ROOT / "drivers/AppleAgxGpu/cores/agx-cmdstream-core/agx_cmdstream.c"
QUEUE_MEMORY = ROOT / "drivers/AppleAgxGpu/src/driver/queue_memory.c"
RECOVERY = ROOT / "drivers/AppleAgxGpu/src/driver/recovery.c"
SUBMIT = ROOT / "drivers/AppleAgxGpu/src/driver/submit.c"


class ContextDestroyContract(unittest.TestCase):
    def test_fw135_compact_packing_uses_live_identity(self) -> None:
        text = CMDSTREAM.read_text()
        body = re.search(
            r"ntasi_agx_pack_device_control_destroy_context\(.*?\n\}",
            text,
            re.S,
        )
        self.assertIsNotNone(body)
        packed = body.group(0)
        for expression in (
            "buf[0x08] = context->ctx_23",
            "buf[0x11] = context->ctx_0",
            "buf[0x12] = context->ctx_1",
            "buf[0x13] = context->ctx_4",
            "put_u64le(buf + 0x14, context->gpu_context_dva)",
        ):
            self.assertIn(expression, packed)
        self.assertNotIn("buf + 0x1c", packed)

        memory = QUEUE_MEMORY.read_text()
        for offset in ("0x00u", "0x01u", "0x04u", "0x23u"):
            self.assertIn(f"(uint8_t *)cpu + {offset}", memory)
        self.assertIn("AgxkmdHeapAllocationInvalidate(Dev, allocation)", memory)

    def test_irreversible_retry_never_republishes_sent_destroy(self) -> None:
        text = RECOVERY.read_text()
        body = re.search(
            r"AgxkmdRecoveryDestroyContext\(.*?\n\}", text, re.S
        )
        self.assertIsNotNone(body)
        destroy = body.group(0)
        self.assertIn(
            "transaction->state == NTASI_AGX_DEVCTRL_DESTROY_IDLE", destroy
        )
        self.assertIn(
            "transaction->state == NTASI_AGX_DEVCTRL_DESTROY_PUBLISHED", destroy
        )
        self.assertIn(
            "transaction->state != NTASI_AGX_DEVCTRL_DESTROY_SENT", destroy
        )
        self.assertEqual(destroy.count("ntasi_agx_rtkit_transport_send("), 1)
        self.assertLess(
            destroy.index("ntasi_agx_devctrl_destroy_mark_sent"),
            destroy.index("ntasi_agx_devctrl_destroy_observe"),
        )

    def test_ack_precedes_all_queue_backing_retirement(self) -> None:
        submit = SUBMIT.read_text()
        destroy = re.search(r"AgxkmdQueueHwDestroy\(.*?\n\}", submit, re.S)
        self.assertIsNotNone(destroy)
        body = destroy.group(0)
        self.assertLess(
            body.index("AgxkmdRecoveryDestroyContext("),
            body.index("AgxkmdQueueMemoryDispose("),
        )

        memory = QUEUE_MEMORY.read_text()
        retire = re.search(r"AgxkmdQueueMemoryRetire\(.*?\n\}", memory, re.S)
        self.assertIsNotNone(retire)
        retire_body = retire.group(0)
        self.assertIn("Runtime->FirmwareObserved", retire_body)
        self.assertIn("Runtime->ContextDestroyed", retire_body)
        self.assertIn("NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED", retire_body)
        self.assertLess(
            retire_body.index("NTASI_AGX_DEVCTRL_DESTROY_ACKNOWLEDGED"),
            retire_body.index("AgxkmdHeapTransactionRetire"),
        )


if __name__ == "__main__":
    unittest.main()
