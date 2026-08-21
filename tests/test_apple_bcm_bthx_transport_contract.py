"""Source guards for the asynchronous Windows BTHX transport boundary."""

from __future__ import annotations

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\n{name}\s*\(", source)
    if match is None:
        raise AssertionError(f"function not found: {name}")
    start = source.index("{", match.end())
    depth = 0
    for index in range(start, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise AssertionError(f"unterminated function: {name}")


class AppleBcmBthxTransportContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        source = SOURCE.read_text(encoding="utf-8")
        cls.send = function_body(source, "AppleBcmBtSendHciCommand")
        cls.send_acl = function_body(source, "AppleBcmBtEnqueueAclFrame")
        cls.service = function_body(source, "AppleBcmBtServiceBthx")
        cls.drain = function_body(source, "AppleBcmBtDrainCompletionRings")

    def test_host_command_write_completes_before_controller_reply(self) -> None:
        enqueue_complete = self.send.index("if (!SuppressPublish)")
        controller_wait = self.send.index("AppleBcmBtWaitRouted(")
        self.assertLess(enqueue_complete, controller_wait)
        self.assertIn("return STATUS_SUCCESS;", self.send[enqueue_complete:controller_wait])

    def test_write_result_is_data_length_not_packet_type(self) -> None:
        write_case = self.service[
            self.service.index("case AppleBcmBtBthxRequestWriteHci:"):
            self.service.index("case AppleBcmBtBthxRequestReadHci:")
        ]
        self.assertIn(
            "*(ULONG *)output = AppleBcmBtBthxWriteBytes(hci->DataLen);",
            write_case,
        )
        self.assertIn("AppleBcmBtBthxWriteInformation()", write_case)
        self.assertNotIn("*(BTHX_HCI_PACKET_TYPE *)output", write_case)

    def test_acl_head_is_published_before_doorbell(self) -> None:
        payload_barrier = self.send_acl.index("AppleBcmDartArenaWriteBarrier();")
        head_publish = self.send_acl.index(
            "state->TransferHead[AppleBcmBtAclH2D] = next;"
        )
        head_barrier = self.send_acl.index(
            "AppleBcmDartArenaWriteBarrier();", payload_barrier + 1
        )
        doorbell = self.send_acl.index("APPLE_BCM_BT_BAR0_DOORBELL")
        self.assertLess(payload_barrier, head_publish)
        self.assertLess(head_publish, head_barrier)
        self.assertLess(head_barrier, doorbell)

    def test_bthx_never_receives_unvalidated_firmware_frames(self) -> None:
        self.assertIn("AppleBcmBtEventCompletionIsPublishable(", self.drain)
        self.assertIn("AppleBcmBtValidateHciAclFrame(aclData", self.drain)
        self.assertIn("AppleBcmBtFrameKindMalformed", self.drain)


if __name__ == "__main__":
    unittest.main()
