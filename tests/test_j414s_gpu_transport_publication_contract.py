#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source contract for direct ASC queue publication in the Windows KMD."""

import pathlib
import unittest


REPO = pathlib.Path(__file__).resolve().parents[1]
DRIVER = REPO / "drivers" / "AppleAgxGpu" / "src" / "driver"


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
                return source[brace:index + 1]
    raise AssertionError(f"unterminated function {name}")


class J414sGpuTransportPublicationContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.publication = (DRIVER / "publication.c").read_text()
        cls.submit = (DRIVER / "submit.c").read_text()
        cls.queue_memory = (DRIVER / "queue_memory.c").read_text()
        cls.send = function_body(
            cls.publication, "AgxkmdPublicationAscSend(")
        cls.commit = function_body(
            cls.publication,
            "AgxkmdSubmissionPublicationCommitTransportLocked(")
        cls.enqueue = function_body(cls.submit, "AgxkmdSubmitEnqueue(")

    def test_callback_is_direct_apple_asc_endpoint_21(self):
        self.assertIn("NTASI_AGX_EP_DOORBELL == 0x21u", self.publication)
        self.assertIn("Endpoint != NTASI_AGX_EP_DOORBELL", self.send)
        self.assertIn("message.endpoint = Endpoint", self.send)
        self.assertIn("oneAttempt = runtime->Dev->AscTransport", self.send)
        self.assertIn("oneAttempt.poll_limit = 1u", self.send)
        self.assertIn("ntasi_asc_send(&oneAttempt", self.send)
        self.assertIn(
            "ntasi_agx_transport_classify_apple_asc_send_result(rc)",
            self.send,
        )
        self.assertNotIn("ntasi_agx_rtkit_transport_send", self.send)

    def test_full_retains_exact_transport_and_never_rolls_back_prefix(self):
        rollback_gate = self.commit.index(
            "ntasi_agx_transport_can_rollback(")
        irreversible_gate = self.commit.index(
            "ntasi_agx_transport_is_irreversible(")
        consume = self.commit.index(
            "ntasi_agx_publication_coordinator_consume_irreversible(")
        retry = self.commit.index(
            "if (rc == NTASI_AGX_TRANSPORT_ERR_PLATFORM)")
        free = self.commit.index("AgxkmdPublicationFree(Runtime)", retry)
        self.assertLess(rollback_gate, irreversible_gate)
        self.assertLess(irreversible_gate, consume)
        self.assertLess(consume, retry)
        self.assertLess(retry, free)
        self.assertIn("*OutIrreversible = TRUE", self.commit)
        self.assertIn("Runtime->TransportPrepared", self.commit)
        self.assertIn("Runtime->BackingConsumed", self.commit)

    def test_first_accepted_doorbell_marks_queue_backing_observed(self):
        irreversible = self.commit.index(
            "ntasi_agx_transport_is_irreversible(")
        observed = self.commit.index(
            "AgxkmdQueueMemoryMarkFirmwareObserved(")
        consume = self.commit.index(
            "ntasi_agx_publication_coordinator_consume_irreversible(")
        self.assertLess(irreversible, observed)
        self.assertLess(observed, consume)

    def test_only_unobserved_queue_backing_bypasses_quarantine(self):
        retire = function_body(
            self.queue_memory, "\nAgxkmdQueueMemoryRetire(")
        abort = function_body(
            self.queue_memory, "\nAgxkmdQueueMemoryAbort(")
        self.assertIn("Runtime->FirmwareObserved ?", retire)
        self.assertIn("AgxkmdHeapTransactionRetire", retire)
        self.assertIn("AgxkmdHeapTransactionDiscardUnobserved", retire)
        self.assertIn("AgxkmdHeapTransactionDiscardUnobserved", abort)

    def test_irreversible_visibility_publishes_before_failure_check(self):
        commit = self.enqueue.index(
            "AgxkmdSubmissionPublicationCommitTransportLocked(")
        publish = self.enqueue.index("ntasi_agx_queue_publish(")
        transport_failure = self.enqueue.index(
            "if (!NT_SUCCESS(status))", publish)
        rollback = self.enqueue.index("goto rollback", transport_failure)
        self.assertLess(commit, publish)
        self.assertLess(publish, transport_failure)
        self.assertLess(transport_failure, rollback)

    def test_submission_lock_spans_send_and_ledger_publish(self):
        lock = self.enqueue.index("WdfSpinLockAcquire(Dev->SubmissionLock)",
                                  self.enqueue.index(
                                      "StagePreDoorbellLocked("))
        commit = self.enqueue.index(
            "AgxkmdSubmissionPublicationCommitTransportLocked(", lock)
        publish = self.enqueue.index("ntasi_agx_queue_publish(", commit)
        unlock = self.enqueue.index(
            "WdfSpinLockRelease(Dev->SubmissionLock)", publish)
        self.assertLess(lock, commit)
        self.assertLess(commit, publish)
        self.assertLess(publish, unlock)

    def test_publication_runtime_is_nonpaged_under_submission_lock(self):
        self.assertIn("POOL_FLAG_NON_PAGED", self.publication)
        self.assertNotIn("POOL_FLAG_PAGED", self.publication)

    def test_full_retries_without_holding_submission_spin_lock(self):
        loop = self.enqueue.index("for (;;)")
        lock = self.enqueue.index(
            "WdfSpinLockAcquire(Dev->SubmissionLock)", loop)
        commit = self.enqueue.index(
            "AgxkmdSubmissionPublicationCommitTransportLocked(", lock)
        unlock = self.enqueue.index(
            "WdfSpinLockRelease(Dev->SubmissionLock)", commit)
        delay = self.enqueue.index("KeDelayExecutionThread(", unlock)
        stop = self.enqueue.index("StopRequested", unlock)
        deadline = self.enqueue.index("transportDeadline", unlock)
        self.assertLess(lock, commit)
        self.assertLess(commit, unlock)
        self.assertLess(unlock, stop)
        self.assertLess(stop, deadline)
        self.assertLess(deadline, delay)
        self.assertIn("status != STATUS_IO_TIMEOUT", self.enqueue)

    def test_failure_retains_completion_aliases_until_queue_fail(self):
        publish = self.enqueue.index("ntasi_agx_queue_publish(")
        queue_status = self.enqueue.index("AgxkmdQueueStatus(rc)", publish)
        fail_jump = self.enqueue.index("goto rollback", queue_status)
        clear_completion = self.enqueue.index(
            "PreparedSubmissionCompletion[slot] = NULL", fail_jump)
        self.assertLess(publish, queue_status)
        self.assertLess(queue_status, fail_jump)
        self.assertLess(fail_jump, clear_completion)
        abort = self.enqueue.index(
            "AgxkmdSubmissionAbortPreparedLocked(Dev, slot)",
            clear_completion,
        )
        self.assertLess(clear_completion, abort)

    def test_stop_intent_is_visible_before_queue_lock_wait(self):
        ioctl = (DRIVER / "ioctl.c").read_text()
        stop = function_body(ioctl, "AgxkmdEvtIoStop(")
        publish = stop.index("InterlockedExchange(&requestContext->StopRequested, 1)")
        queue_lock = stop.index("WdfWaitLockAcquire(dev->QueueLock")
        self.assertLess(publish, queue_lock)


if __name__ == "__main__":
    unittest.main()
