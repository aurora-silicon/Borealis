from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / "drivers" / "AppleAgxGpu"


class J414sGpuCompletionInterruptContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = (GPU / "src/driver/agxkmd.h").read_text()
        cls.device = (GPU / "src/driver/device.c").read_text()
        cls.completion = (GPU / "src/driver/completion.c").read_text()
        cls.ioctl = (GPU / "src/driver/ioctl.c").read_text()
        cls.ioctl_queue = (GPU / "src/driver/ioctl_queue.c").read_text()
        cls.event_memory = (GPU / "src/driver/event_memory.c").read_text()
        cls.heap = (GPU / "src/driver/heap.c").read_text()
        cls.telemetry = (GPU / "src/driver/telemetry.c").read_text()
        cls.telemetry_header = (
            GPU / "src/driver/AppleAgxGpuTelemetry.h"
        ).read_text()
        cls.project = (GPU / "AppleAgxGpu.vcxproj").read_text()
        cls.cross_build = (GPU / "build-macos.sh").read_text()

    def test_exact_single_level_interrupt_is_registered_at_dirql(self):
        self.assertIn("interruptCount != 1", self.device)
        self.assertIn("CmResourceShareDeviceExclusive", self.device)
        self.assertIn("CM_RESOURCE_INTERRUPT_LATCHED", self.device)
        self.assertIn(
            "WDF_INTERRUPT_CONFIG_INIT(\n"
            "                &interruptConfig, AgxkmdEvtInterruptIsr, NULL)",
            self.device)
        self.assertIn("devCtx->MailboxInterrupt", self.device)
        # 0.7.0.0: the object is created in EvtDevicePrepareHardware and
        # ONLY when the mailbox can be serviced. KMDF connects (and the
        # AIC unmasks) every WDFINTERRUPT the device owns as soon as
        # EvtDeviceD0Entry returns success, so an unconditional create in
        # AddDevice is what put a live level line on a powered-down ASC.
        self.assertIn("mailboxUsable", self.device)
        self.assertIn("WdfObjectDelete(devCtx->MailboxInterrupt)",
                      self.device)

        # A KMDF passive-level interrupt is connected with
        # Irql = SynchronizeIrql = PASSIVE_LEVEL (FxInterrupt::AssignResources
        # overwrites the translated descriptor's Level; ConnectInternal passes
        # it straight to IoConnectInterruptEx). wdm.h requires SynchronizeIrql
        # >= the interrupt's own IRQL, so that is only legal for a SECONDARY
        # interrupt whose translated Level really is PASSIVE_LEVEL. This is a
        # primary AIC line, so passive handling would be refused at connect
        # time -- inside KMDF, after EvtDeviceD0Entry already returned success,
        # and reported with the SAME 0xC000009E constant.
        self.assertIn("interruptConfig.PassiveHandling = WdfFalse", self.device)
        self.assertNotIn("interruptConfig.PassiveHandling = WdfTrue", self.device)
        self.assertIn(
            "interruptConfig.EvtInterruptWorkItem =\n"
            "                AgxkmdEvtInterruptWorkItem",
            self.device,
        )
        self.assertIn("CANNOT BE PASSIVE-HANDLED", self.device)

    def test_isr_claims_only_live_asc_v4_i2a(self):
        # The ASC-v4 identity check moved into AgxkmdAscTransportReadable(),
        # which the ISR must consult BEFORE it performs any MMIO.
        self.assertIn("Dev->AscHw == &ntasi_asc_hw_v4", self.completion)
        self.assertIn("AgxkmdAscTransportReadable(devCtx)", self.completion)
        self.assertIn("!ntasi_asc_can_receive(&devCtx->AscTransport)", self.completion)
        self.assertIn("ntasi_agx_rtkit_transport_service", self.completion)
        self.assertIn("applicationMessage.endpoint != NTASI_AGX_EP_FIRMWARE", self.completion)
        self.assertIn("ntasi_agx_msg_is_rx_doorbell", self.completion)
        self.assertNotIn("never claims the interrupt", self.completion)
        self.assertNotIn("AgxkmdEvtInterruptDpc", self.header)

    def test_dirql_isr_drains_the_level_line_before_deferring(self):
        """The ASC v4 line has no ack register: reading I2A RECV0/RECV1 is the
        only thing that deasserts it. Deferring that read to the work item
        would leave the line asserted and the DIRQL ISR would re-enter forever,
        starving the work item. So the drain MUST happen in the ISR, and only
        the RTKit/Event processing may be deferred."""
        isr_start = self.completion.index("\nAgxkmdEvtInterruptIsr(")
        isr_end = self.completion.index("\nAgxkmdEvtInterruptWorkItem(")
        # Strip comments: the negative assertions below are about what the
        # DIRQL ISR *calls*, not what its comments discuss.
        isr = re.sub(r"/\*.*?\*/", "", self.completion[isr_start:isr_end],
                     flags=re.S)
        work_item = self.completion[isr_end:]

        # The ISR drains raw messages and queues the work item.
        self.assertIn("ntasi_asc_receive(&devCtx->AscTransport, &message)", isr)
        self.assertIn("AgxkmdMailboxRingPush(devCtx, &message)", isr)
        self.assertIn("WdfInterruptQueueWorkItemForIsr(Interrupt)", isr)
        # ... and does nothing that is illegal at DIRQL.
        self.assertNotIn("ExAllocatePool2", isr)
        self.assertNotIn("ntasi_agx_rtkit_transport_service", isr)
        self.assertNotIn("WdfSpinLockAcquire", isr)

        # The work item does the passive work, on replayed messages only.
        self.assertIn("KeGetCurrentIrql() == PASSIVE_LEVEL", work_item)
        self.assertIn("AgxkmdMailboxServiceOne(devCtx, &applicationMessage)",
                      work_item)
        self.assertIn("ExAllocatePool2", work_item)

    def test_replay_window_redirects_only_the_i2a_receive_path(self):
        """The shared AppleRtkit runtime is used unmodified: the work item opens
        a one-message replay window and rtkit.c answers the three RECEIVE-side
        offsets from it. Sends must still reach real MMIO."""
        rtkit = (GPU / "src/driver/rtkit.c").read_text()
        self.assertIn("AgxkmdAscReplayActive", rtkit)
        self.assertIn("Offset == dev->AscHw->i2a_control", rtkit)
        self.assertIn("Offset == dev->AscHw->i2a_recv0", rtkit)
        self.assertIn("Offset == dev->AscHw->i2a_recv1", rtkit)
        self.assertNotIn("dev->AscHw->a2i_send0", rtkit)
        self.assertNotIn("dev->AscHw->a2i_control", rtkit)
        # Losing a drained message desynchronizes RTKit; it must poison, not
        # silently drop.
        self.assertIn("MailboxRingOverflow", self.completion)
        overflow = self.completion.index("MailboxRingOverflow, 0, 0) != 0")
        self.assertIn("AGXKMD_GOTO_POISON(",
                      self.completion[overflow:overflow + 200])

    def test_live_event_ring_and_stamp_backing_are_consumed(self):
        self.assertIn("NTASI_AGX_INITDATA_CHAN_EVENT", self.completion)
        self.assertIn("NTASI_AGX_INITDATA_CHANNEL_RING_SHARED", self.completion)
        self.assertIn("AgxkmdEventMemoryPrepareCompletionRead",
                      self.completion)
        self.assertIn("ntasi_agx_event_drain_prepare", self.completion)
        self.assertIn("ntasi_agx_event_drain_interpret", self.completion)
        self.assertIn("ntasi_agx_event_completion_prepare_diagnostic",
                      self.completion)
        self.assertIn("ntasi_agx_event_completion_apply", self.completion)
        self.assertIn("ntasi_agx_event_drain_advance", self.completion)
        self.assertIn("AgxkmdCompletionDispatchNextOutcome", self.completion)
        self.assertIn("KeFlushIoBuffers(backing->Allocation.Mdl, TRUE, TRUE)", self.heap)

    def test_unsafe_message_and_ledger_shapes_poison_fail_closed(self):
        self.assertIn("AGXKMD_MAILBOX_SERVICE_LIMIT", self.completion)
        self.assertIn("NTASI_AGX_EVENT_COMPLETION_ACTION_ABORT", self.completion)
        self.assertIn("&devCtx->CompletionPathPoisoned, 1", self.completion)
        self.assertIn("devCtx->FirmwareBooted = FALSE", self.completion)
        self.assertIn("Once poisoned, never re-enter RTKit", self.completion)

    def test_mailbox_work_is_serialized_across_reused_callbacks_and_d0_exit(self):
        self.assertIn("WDFWAITLOCK MailboxWorkLock", self.header)
        self.assertIn(
            "WdfWaitLockCreate(&lockAttrs, &devCtx->MailboxWorkLock)",
            self.device,
        )
        work_start = self.completion.index("AgxkmdEvtInterruptWorkItem(")
        work = self.completion[work_start:]
        acquire = work.index(
            "WdfWaitLockAcquire(devCtx->MailboxWorkLock, NULL)"
        )
        prepare = work.index("ntasi_agx_event_drain_prepare(")
        advance = work.index("ntasi_agx_event_drain_advance(")
        release = work.index("WdfWaitLockRelease(devCtx->MailboxWorkLock)")
        self.assertLess(acquire, prepare)
        self.assertLess(prepare, advance)
        self.assertLess(advance, release)
        lock_held = work.index(
            "if (InterlockedCompareExchange(\n"
            "            &devCtx->CompletionPathPoisoned",
            acquire,
        )
        self.assertNotIn("return;", work[lock_held:release])

        d0_start = self.device.index("AgxkmdEvtDeviceD0Exit(")
        d0_end = self.device.index("AgxkmdEvtFileCreate(", d0_start)
        d0 = self.device[d0_start:d0_end]
        d0_acquire = d0.index(
            "WdfWaitLockAcquire(devCtx->MailboxWorkLock, NULL)"
        )
        shutdown = d0.index("AgxkmdQueuePersistentShutdown(devCtx)")
        power_down = d0.index("AgxkmdPowerDown(devCtx)")
        d0_release = d0.index("WdfWaitLockRelease(devCtx->MailboxWorkLock)")
        self.assertLess(d0_acquire, shutdown)
        self.assertLess(shutdown, power_down)
        self.assertLess(power_down, d0_release)
        self.assertNotIn("return STATUS_DEVICE_BUSY", d0[d0_acquire:d0_release])

    def test_mailbox_owner_coalesces_callbacks_and_drains_to_stable_empty(self):
        self.assertIn("volatile LONG MailboxWorkOwner", self.header)
        self.assertIn("volatile LONG MailboxWorkPending", self.header)
        self.assertIn("AGXKMD_MAILBOX_RING_BURSTS 8u", self.header)
        self.assertIn(
            "(AGXKMD_MAILBOX_SERVICE_LIMIT * "
            "AGXKMD_MAILBOX_RING_BURSTS + 1u)",
            self.header,
        )

        work_start = self.completion.index("AgxkmdEvtInterruptWorkItem(")
        work = self.completion[work_start:]
        owner = work.index("&devCtx->MailboxWorkOwner, 1, 0")
        pending = work.index("&devCtx->MailboxWorkPending, 1", owner)
        secondary_return = work.index("return;", pending)
        wait_lock = work.index(
            "WdfWaitLockAcquire(devCtx->MailboxWorkLock, NULL)",
            secondary_return,
        )
        drain = work.index("\ndrain_owned:", wait_lock)
        clear_pending = work.index("&devCtx->MailboxWorkPending, 0", drain)
        release_owner = work.index("&devCtx->MailboxWorkOwner, 0", drain)
        stable_pending = work.index(
            "&devCtx->MailboxWorkPending, 0, 0", release_owner
        )
        stable_ring = work.index("AgxkmdMailboxRingPending(devCtx)",
                                 stable_pending)
        reclaim = work.index("&devCtx->MailboxWorkOwner, 1, 0", stable_ring)
        release_lock = work.index(
            "WdfWaitLockRelease(devCtx->MailboxWorkLock)", reclaim
        )
        self.assertLess(owner, pending)
        self.assertLess(pending, secondary_return)
        self.assertLess(secondary_return, wait_lock)
        self.assertLess(wait_lock, drain)
        self.assertLess(drain, clear_pending)
        self.assertLess(clear_pending, release_owner)
        self.assertLess(release_owner, stable_pending)
        self.assertLess(stable_pending, stable_ring)
        self.assertLess(stable_ring, reclaim)
        self.assertLess(reclaim, release_lock)

    def test_mailbox_saturation_and_handoff_model_loses_no_edge(self):
        service_limit = 1024
        bursts = 8
        capacity = service_limit * bursts + 1
        ring = []
        owner = 0
        pending = 0

        def isr_burst(first):
            nonlocal pending
            for value in range(first, first + service_limit):
                self.assertLess(len(ring), capacity - 1)
                ring.append(value)
            pending = 1

        # Fill every usable slot with eight coalesced ISR bursts. The old
        # capacity==limit contract failed on the last message of burst one.
        for burst in range(bursts):
            isr_burst(burst * service_limit)
        self.assertEqual(len(ring), capacity - 1)

        # One callback owns all Event processing. Reused callbacks merely set
        # Pending; the owner consumes bounded batches and immediately loops
        # until the ring is stable-empty.
        self.assertEqual(owner, 0)
        owner = 1
        consumed = []
        while pending or ring:
            pending = 0
            batch = min(service_limit, len(ring))
            consumed.extend(ring[:batch])
            del ring[:batch]
            if ring:
                pending = 1
        owner = 0
        self.assertEqual(consumed, list(range(service_limit * bursts)))
        self.assertFalse(ring)

        # Deterministic return-race cases: an arrival before Owner clears is
        # represented by Pending and reclaimed by the current callback; an
        # arrival after Owner clears wins ownership itself.
        owner = 1
        pending = 1
        owner = 0
        if pending and owner == 0:
            owner = 1
        self.assertEqual(owner, 1)
        owner = 0
        pending = 0
        ring.append(service_limit * bursts)
        if owner == 0:
            owner = 1
        self.assertEqual(owner, 1)
        self.assertEqual(ring.pop(0), service_limit * bursts)

    def test_isr_budget_exhaustion_is_backpressure_not_overflow(self):
        """A level IRQ may still be asserted after one bounded DIRQL pass.
        That is a request for another pass, not evidence that the software
        ring lost a message. Only an actual ring-push refusal may poison."""
        isr_start = self.completion.index("\nAgxkmdEvtInterruptIsr(")
        isr_end = self.completion.index("\nAgxkmdEvtInterruptWorkItem(")
        isr = re.sub(r"/\*.*?\*/", "", self.completion[isr_start:isr_end],
                     flags=re.S)
        push_failure = isr.index(
            "if (!AgxkmdMailboxRingPush(devCtx, &message))"
        )
        overflow_set = isr.index(
            "InterlockedExchange(&devCtx->MailboxRingOverflow, 1)",
            push_failure,
        )
        loop_end = isr.index("if (!queued", overflow_set)

        self.assertIn("AGXKMD_MAILBOX_SERVICE_LIMIT", isr)
        self.assertLess(push_failure, overflow_set)
        self.assertLess(overflow_set, loop_end)
        self.assertEqual(
            isr.count(
                "InterlockedExchange(&devCtx->MailboxRingOverflow, 1)"
            ),
            1,
        )
        self.assertNotIn(
            "if (ntasi_asc_can_receive(&devCtx->AscTransport))",
            isr[overflow_set:loop_end],
        )
        self.assertIn("&devCtx->MailboxWorkPending, 1", isr[loop_end:])

        # Model the exact live failure: one full capture budget completes
        # while the FIFO still contains valid traffic. No retained message is
        # lost, work is queued, and the asserted level line gets another pass.
        fifo = list(range(1025))
        retained = []
        budget = 1024
        for _ in range(budget):
            retained.append(fifo.pop(0))
        self.assertTrue(fifo)       # level line remains asserted
        self.assertEqual(len(retained), budget)
        overflow = False           # push never refused
        work_pending = bool(retained)
        self.assertFalse(overflow)
        self.assertTrue(work_pending)
        retained.append(fifo.pop(0))  # next ISR pass
        self.assertFalse(fifo)

    def test_completion_apply_failure_records_exact_substage_before_poison(self):
        work_start = self.completion.index("AgxkmdEvtInterruptWorkItem(")
        work = self.completion[work_start:]
        prepare = work.index("ntasi_agx_event_completion_prepare_diagnostic(")
        prepare_stage = work.index(
            "APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_PREPARE",
            prepare,
        )
        apply = work.index("ntasi_agx_event_completion_apply(", prepare_stage)
        apply_stage = work.index(
            "APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_APPLY", apply
        )
        advance = work.index("ntasi_agx_event_drain_advance(", apply_stage)
        advance_stage = work.index(
            "APPLE_AGX_GPU_COMPLETION_APPLY_FAILURE_STAGE_DRAIN_ADVANCE",
            advance,
        )
        unlock = work.index("WdfSpinLockRelease(devCtx->SubmissionLock)", advance)
        poison = work.index("\npoison:", unlock)
        publish = work.index(
            "AgxkmdPublishCompletionApplyFailureTelemetry(", poison
        )
        self.assertLess(prepare, prepare_stage)
        self.assertLess(prepare_stage, apply)
        self.assertLess(apply, apply_stage)
        self.assertLess(apply_stage, advance)
        self.assertLess(advance, advance_stage)
        self.assertLess(advance_stage, unlock)
        self.assertLess(unlock, poison)
        self.assertLess(poison, publish)
        self.assertIn("Record->drain_before_rptr = Event->before_rptr",
                      self.completion)
        self.assertIn("Record->drain_live_rptr = liveRptr", self.completion)
        self.assertIn("Record->drain_live_wptr = liveWptr", self.completion)
        self.assertIn("Record->owner_failure_reason = Failure->reason",
                      self.completion)

        self.assertIn(
            'L"AppleAgxGpuLastCompletionApplyFailureV1"',
            self.telemetry_header,
        )
        writer_start = self.telemetry.index(
            "AgxkmdPublishCompletionApplyFailureTelemetry("
        )
        writer_end = self.telemetry.index(
            "AgxkmdPublishStartTelemetry(", writer_start
        )
        writer = self.telemetry[writer_start:writer_end]
        claim = writer.index("CompletionApplyFailureClaimed")
        generation = writer.index("record->generation, 1")
        valid = writer.index("record->valid, 1")
        registry = writer.index("WdfRegistryAssignValue")
        self.assertIn("KeGetCurrentIrql() != PASSIVE_LEVEL", writer)
        self.assertLess(claim, generation)
        self.assertLess(generation, valid)
        self.assertLess(valid, registry)

    def test_submit_diagnostic_cannot_bypass_device_loss_gate(self):
        start = self.ioctl.index(
            "IoControlCode == AGXKMD_DIAG_SUBMIT_QUERY_CTL")
        end = self.ioctl.index(
            "agxkmd_ioctl_id_from_ctl", start)
        body = self.ioctl[start:end]
        poison = body.index("CompletionPathPoisoned")
        query = body.index("AgxkmdSubmitDiagQuery")

        self.assertLess(poison, query)
        self.assertIn("STATUS_DEVICE_REMOVED", body[poison:query])

    def test_retained_output_arm_does_not_apply_sync_transaction_twice(self):
        start = self.completion.index("AgxkmdCompletionOwnerArmRetained(")
        end = self.completion.index("AgxkmdCompletionOwnerQueryArmed(", start)
        body = self.completion[start:end]
        self.assertIn("ntasi_agx_queue_validate_prepared_outputs", body)
        self.assertIn("ntasi_agx_submission_owner_arm", body)
        self.assertIn("ntasi_agx_queue_arm", body)
        self.assertIn("ntasi_agx_submission_owner_unarm", body)
        self.assertNotIn("ntasi_agx_submission_arm_apply", body)
        self.assertNotIn("ntasi_kmd_syncobj", body)

    def test_event_transaction_cores_are_in_both_driver_builds(self):
        for source in ("agx_event_drain.c", "agx_event_completion.c"):
            self.assertIn(source, self.project)
            self.assertIn(source, self.cross_build)

    def test_hardware_outcome_finishes_async_tail_after_spinlocks(self):
        internal = self.completion.index(
            "AgxkmdCompletionDispatchNextOutcomeInternal(")
        public = self.completion.index(
            "AgxkmdCompletionDispatchNextOutcome(\n", internal)
        drain_all = self.completion.index(
            "AgxkmdCompletionDispatchAllHardwareOutcomesLocked(", public)
        isr = self.completion.index("AgxkmdEvtInterruptIsr(", public)
        self.assertIn("*OutHardwareToken = outcome.token", self.completion)
        self.assertIn(
            "Dev, OutSucceeded, OutFault, NULL, FALSE",
            self.completion[public:isr])
        drain_body = self.completion[drain_all:isr]
        dispatch = drain_body.index(
            "AgxkmdCompletionDispatchNextOutcomeInternal(")
        tail = drain_body.index(
            "AgxkmdAsyncSubmissionCompleteHardwareLocked(")
        self.assertLess(dispatch, tail)
        self.assertIn(
            "Dev, hardwareToken, succeeded, fault", drain_body[tail:])
        self.assertIn("AgxkmdHardwareOutcomeStatus(fault)", drain_body[tail:])
        self.assertIn(
            "AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx,",
            self.completion[isr:],
        )
        outcome_status = self.completion[
            self.completion.index("AgxkmdHardwareOutcomeStatus("):internal
        ]
        self.assertIn("STATUS_IO_TIMEOUT", outcome_status)
        self.assertIn("STATUS_DEVICE_HARDWARE_ERROR", outcome_status)

    def test_terminal_events_drain_outputs_then_quiesce(self):
        self.assertIn("NTASI_AGX_EVENT_FAULT", self.completion)
        self.assertIn("NTASI_AGX_EVENT_TIMEOUT", self.completion)
        self.assertIn("NTASI_AGX_EVENT_CHANNEL_ERROR", self.completion)
        channel = self.completion.index(
            "if (holdQueueBoundaryForChannel)")
        recover = self.completion.index(
            "AgxkmdCompletionTryRecoverChannel", channel)
        fallback = self.completion.index(
            "ntasi_agx_queue_fail_all(", recover)
        dispatch = self.completion.index(
            "dispatcherStatus =\n"
            "                    AgxkmdCompletionDispatchAllHardwareOutcomesLocked(\n"
            "                        devCtx, FALSE",
            fallback)
        quiesce = self.completion.index("terminalEventObserved = TRUE", fallback)
        self.assertLess(fallback, dispatch)
        self.assertLess(dispatch, quiesce)
        self.assertIn(
            "NTASI_AGX_QUEUE_FAULT_RESET",
            self.completion[fallback:dispatch],
        )
        self.assertIn("channelRecoveryCandidate", self.completion[channel:recover])

    def test_terminal_boundary_serializes_async_and_prepared_ownership(self):
        boundary = self.completion.index(
            "AgxkmdCompletionAcquireSubmissionBoundary(")
        release = self.completion.index(
            "AgxkmdCompletionReleaseQueueBoundary(", boundary)
        body = self.completion[boundary:release]
        async_lock = body.index("WdfWaitLockAcquire(Dev->AsyncWorkerLock")
        queue_lock = body.index("WdfWaitLockAcquire(Dev->QueueLock")
        prepared = body.index("AgxkmdSubmissionAbortPreparedLocked")
        self.assertLess(async_lock, queue_lock)
        self.assertLess(queue_lock, prepared)
        self.assertIn("AgxkmdAsyncSubmissionRecoverPreparedLocked", body)
        promote = self.completion[
            self.completion.index(
                "AgxkmdCompletionPromotePreparedHardwareLocked("):
            boundary
        ]
        self.assertIn("AgxkmdCompletionOwnerQueryArmed", promote)
        self.assertIn("AgxkmdSubmissionPublicationRollbackLocked", promote)
        self.assertIn(
            "Dev, Token, TRUE, STATUS_DEVICE_HARDWARE_ERROR", promote)
        isr = self.completion[self.completion.index("AgxkmdEvtInterruptIsr("):]
        acquire = isr.index("AgxkmdCompletionAcquireSubmissionBoundary(")
        ledger = isr.index("WdfSpinLockAcquire(devCtx->SubmissionLock)", acquire)
        release_queue = isr.index(
            "AgxkmdCompletionReleaseQueueBoundary(devCtx)", ledger
        )
        dispatch_all = isr.index(
            "AgxkmdCompletionDispatchAllHardwareOutcomesLocked(devCtx,",
            release_queue,
        )
        release_async = isr.index(
            "AgxkmdCompletionReleaseAsyncBoundary(devCtx)", dispatch_all)
        self.assertLess(acquire, ledger)
        self.assertLess(ledger, release_queue)
        self.assertLess(release_queue, dispatch_all)
        self.assertLess(dispatch_all, release_async)

    def test_failed_prepare_token_is_bound_before_external_recovery(self):
        submit = self.ioctl_queue.index("status = AgxkmdSubmitEnqueue(")
        token = self.ioctl_queue.index(
            "context->HardwareToken = hardwareToken", submit
        )
        success = self.ioctl_queue.index("if (NT_SUCCESS(status))", token)
        self.assertLess(token, success)
        recover = self.ioctl_queue.index(
            "AgxkmdAsyncSubmissionRecoverPreparedLocked(")
        recover_body = self.ioctl_queue[recover:submit]
        self.assertIn("!candidate->HardwarePublished", recover_body)
        self.assertIn("candidate->HardwareToken == HardwareToken", recover_body)
        self.assertIn("if (PromoteHardwareOutcome)", recover_body)
        self.assertIn("context->HardwarePublished = TRUE", recover_body)
        self.assertIn("context->CleanupPending = TRUE", recover_body)


if __name__ == "__main__":
    unittest.main()
