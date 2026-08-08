#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the Windows SUBMIT adapter's irreversible ASC publication boundary."""

import pathlib
import re
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
SUBMIT = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" / "submit.c"
)
HEADER = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" / "agxkmd.h"
)
IOCTL_QUEUE = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" /
    "ioctl_queue.c"
)
SUBMISSION_MEMORY = (
    REPO / "drivers" / "AppleAgxGpu" / "src" / "driver" /
    "submission_memory.c"
)


def function_body(source: str, name: str) -> str:
    start = source.index(name)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace : index + 1]
    raise AssertionError(f"unterminated function {name}")


def executable_text(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    source = re.sub(r"//.*?$", "", source, flags=re.M)
    source = re.sub(r'"(?:\\.|[^"\\])*"', '""', source)
    return source


class J414sGpuSubmitPreArmContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SUBMIT.read_text(encoding="utf-8")
        cls.header = HEADER.read_text(encoding="utf-8")
        cls.ioctl_queue_source = IOCTL_QUEUE.read_text(encoding="utf-8")
        cls.submission_memory_source = SUBMISSION_MEMORY.read_text(
            encoding="utf-8"
        )
        cls.enqueue = function_body(cls.source, "AgxkmdSubmitEnqueue(")
        cls.ioctl_submit = function_body(
            cls.ioctl_queue_source, "AgxkmdIoctlSubmit("
        )
        cls.abort = function_body(
            cls.source, "AgxkmdSubmissionAbortPreparedLocked("
        )
        cls.memory_prepare = function_body(
            cls.submission_memory_source, "AgxkmdSubmissionMemoryPrepare("
        )

    def test_non_render_commands_start_with_no_scene_sentinel(self):
        initialize = self.memory_prepare.index(
            "runtime->SceneSlot[i] = UINT32_MAX;"
        )
        assign_render = self.memory_prepare.index(
            "AgxkmdQueueMemorySceneBegin("
        )
        self.assertLess(initialize, assign_render)

    def test_enqueue_reaches_exact_pre_doorbell_boundary(self):
        required = (
            "ntasi_agx_queue_prepare(",
            "AgxkmdSubmissionMemoryPrepare(",
            "AgxkmdSubmissionMemoryMaterialize(",
            "AgxkmdSubmissionMemoryPublishBacking(",
            "AgxkmdSubmissionMemoryDetachCompletion(",
            "AgxkmdCompletionOwnerRegister(",
            "AgxkmdCompletionOwnerArmRetained(",
            "AgxkmdSubmissionPublicationStagePreDoorbellLocked(",
            "AgxkmdSubmissionPublicationCommitTransportLocked(",
            "ntasi_agx_queue_publish(",
        )
        positions = [self.enqueue.index(item) for item in required]
        self.assertEqual(positions, sorted(positions))
        self.assertGreater(
            self.enqueue.rindex(
                "AgxkmdSubmissionAbortPreparedLocked(Dev, slot)"
            ),
            positions[-1],
        )

    def test_live_boundary_uses_publication_adapter_not_rtkit_wrapper(self):
        code = executable_text(self.enqueue)
        self.assertIn("ntasi_agx_queue_publish(", code)
        for forbidden in ("WRITE_REGISTER_", "AgxkmdRtkit"):
            self.assertNotIn(forbidden, code)

    def test_publication_is_consumed_before_queue_ledger_publish(self):
        stage = self.enqueue.index(
            "AgxkmdSubmissionPublicationStagePreDoorbellLocked("
        )
        commit = self.enqueue.index(
            "AgxkmdSubmissionPublicationCommitTransportLocked("
        )
        publish = self.enqueue.index("ntasi_agx_queue_publish(")
        cleanup = self.enqueue.rindex(
            "AgxkmdSubmissionAbortPreparedLocked(Dev, slot)"
        )
        self.assertLess(stage, commit)
        self.assertLess(commit, publish)
        self.assertLess(publish, cleanup)
        self.assertIn("status != STATUS_IO_TIMEOUT", self.enqueue)
        self.assertIn("AgxkmdSubmissionFailArmedLocked(Dev, Slot)",
                      self.abort)

    def test_dependencies_fail_and_timestamp_dvas_resolve_before_accept(self):
        refusal = self.enqueue.index("Args->in_sync_count != 0")
        reservation = self.enqueue.index("ntasi_agx_queue_prepare(")
        timestamps = self.ioctl_submit.index("AgxkmdAsyncTimestampPrepare(")
        accept = self.ioctl_submit.index("agxkmd_async_accept_uapi(")
        detach = self.ioctl_submit.index("context->Request = NULL")
        complete = self.ioctl_submit.index(
            "WdfRequestComplete(Request, STATUS_SUCCESS)"
        )
        self.assertLess(refusal, reservation)
        self.assertLess(timestamps, accept)
        self.assertLess(accept, detach)
        self.assertLess(detach, complete)
        self.assertNotIn("WdfRequestMarkCancelableEx(", self.ioctl_submit)

    def test_timestamp_input_is_sized_per_hardware_command(self):
        self.assertRegex(
            self.header,
            r"UserTimestamps\s*\[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS\]",
        )
        materialize = self.enqueue.index(
            "AgxkmdSubmissionMemoryMaterialize("
        )
        call = self.enqueue[materialize : materialize + 300]
        self.assertIn("UserTimestamps);", call)
        self.assertNotIn("&UserTimestamps", call)

    def test_cleanup_is_retryable_and_dependency_ordered(self):
        required = (
            "AgxkmdSubmissionPublicationRollbackLocked(",
            "AgxkmdSubmissionFailArmedLocked(",
            "AgxkmdCompletionOwnerAbort(",
            "AgxkmdSubmissionCompletionAbort(",
            "AgxkmdSubmissionCompletionRelease(",
            "AgxkmdSubmissionMemoryAbort(",
            "AgxkmdSubmissionMemoryRelease(",
            "ntasi_agx_queue_abort(",
        )
        (
            publication,
            fail_armed,
            owner_abort,
            completion_abort,
            completion_release,
            memory_abort,
            memory_release,
            queue_abort,
        ) = (self.abort.index(item) for item in required)
        self.assertLess(publication, fail_armed)
        self.assertLess(publication, owner_abort)
        self.assertLess(owner_abort, completion_abort)
        self.assertLess(completion_abort, completion_release)
        self.assertLess(completion_release, memory_abort)
        self.assertLess(memory_abort, memory_release)
        self.assertLess(memory_release, queue_abort)
        for field in (
            "PreparedSubmissionMemory[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionCompletion[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionCompletionRetired[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionToken[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionOwnerSlot[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionOwnerRegistered[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionOwnerArmed[AGXKMD_MAX_QUEUES]",
            "PreparedSubmissionPublication[AGXKMD_MAX_QUEUES]",
        ):
            self.assertIn(field, self.header)

    def test_armed_cleanup_uses_terminal_owner_not_abort(self):
        fail = function_body(
            self.source, "AgxkmdSubmissionFailArmedLocked("
        )
        self.assertLess(
            fail.index("ntasi_agx_queue_fail("),
            fail.index("AgxkmdCompletionDispatchNextOutcome("),
        )
        self.assertNotIn("AgxkmdCompletionOwnerAbort(", fail)
        self.assertIn("NTASI_AGX_QUEUE_FAULT_TRANSPORT", fail)

    def test_destroy_retries_prepared_cleanup_first(self):
        destroy = function_body(self.source, "AgxkmdQueueHwDestroy(")
        self.assertLess(
            destroy.index("AgxkmdSubmissionAbortPreparedLocked(Dev, slot)"),
            destroy.index("ntasi_agx_queue_can_destroy("),
        )


if __name__ == "__main__":
    unittest.main()
