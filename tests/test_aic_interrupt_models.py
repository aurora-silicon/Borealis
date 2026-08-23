# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Executable models of the native-AIC interrupt policy.

Every rule here was established on hardware during the AIC2 bring-up, and each
one has a failure that motivated it: a lost Fast-IPI wake, a timer generation
delivered twice, an EOI that released the wrong owner. The models are reference
implementations of the policy; the tests drive them.

Nothing here reads a source file. Extracted from
tests/test_aic_hal_hardware_contract.py and tests/test_native_aic_contract.py,
which were 1545 lines of which roughly 1100 asserted that particular strings
still appear in particular .c files.
"""

import unittest


class FastIpiPublicationModel:
    """Host model of the HAL's class bitmap plus edge-wake contract."""

    def __init__(self):
        self.pending = 0
        self.rings = 0
        self.active = None

    def publish(self, ipi_class: int, prepare_ok: bool = True):
        if not prepare_ok:
            return False
        self.pending |= 1 << ipi_class
        self.rings += 1
        return True

    def accept(self):
        if not self.pending:
            return None
        bit = self.pending & -self.pending
        self.pending &= ~bit
        self.active = bit.bit_length() - 1
        return self.active

    def eoi(self):
        self.active = None
        if self.pending:
            self.rings += 1

    def spend_transport_on_forwarded_line(self, rearm: bool):
        """Consume one wake without consuming the published IPI class."""
        if rearm and self.pending:
            self.rings += 1

class FastIpiArbitrationModel:
    """Model the IPI/device-lock inversion observed in the 0x1DB capture."""

    def __init__(self):
        self.ipi_pending = True
        self.forward_pending = True
        self.device_lock_held_by_rendezvous_cpu = True
        self.joined_rendezvous = False
        self.blocked_on_device_lock = False

    def accept_transport(self, ipi_first: bool):
        if ipi_first and self.ipi_pending:
            self.ipi_pending = False
            self.joined_rendezvous = True
            return "ipi"
        if self.forward_pending:
            self.forward_pending = False
            self.blocked_on_device_lock = (
                self.device_lock_held_by_rendezvous_cpu
            )
            return "forward"
        if self.ipi_pending:
            self.ipi_pending = False
            self.joined_rendezvous = True
            return "ipi"
        return None

class FastIpiRetryTransactionModel:
    """Model m1n1 generation ownership through the Windows controller EOI."""

    def __init__(self):
        self.generation = 0
        self.deliverable = False
        self.retry_armed = False
        self.hv_inflight = None
        self.hal_transport = None
        self.hal_active = None
        self.physical_commits = 0

    def publish(self):
        self.deliverable = True

    def arm_retry(self):
        if self.hv_inflight is not None:
            self.retry_armed = True

    def begin_event(self):
        if self.hv_inflight is not None and self.retry_armed:
            self.retry_armed = False
            return self.hv_inflight
        if self.hv_inflight is not None or not self.deliverable:
            return None
        self.deliverable = False
        self.generation = (self.generation + 1) & 0x7F
        self.hv_inflight = self.generation
        return self.hv_inflight

    def _commit_transport(self, keep_active):
        assert self.hv_inflight == self.hal_transport
        self.hv_inflight = None
        self.retry_armed = False
        self.physical_commits += 1
        if not keep_active:
            self.hal_transport = None

    def accept(self, raw, regress_early_replay_commit=False):
        if self.hal_active == raw:
            if self.hal_transport != raw:
                return "fatal"
            if regress_early_replay_commit:
                self._commit_transport(keep_active=True)
            return "spurious"
        if self.hal_transport is not None:
            return "fatal"
        self.hal_transport = raw
        self.hal_active = raw
        return "line"

    def eoi(self):
        assert self.hal_active == self.hal_transport
        self._commit_transport(keep_active=False)
        self.hal_active = None

class ActiveTokenSetModel:
    """Model exact-token EOI when Windows completes events out of order."""

    def __init__(self):
        self.active = []
        self.out_of_order = 0
        self.mismatches = 0

    def accept(self, kind, raw):
        self.active.append((kind, raw))

    def eoi(self, raw):
        match = next(
            (
                index
                for index in range(len(self.active) - 1, -1, -1)
                if self.active[index][1] == raw
            ),
            None,
        )
        if match is None:
            self.mismatches += 1
            return None
        if match != len(self.active) - 1:
            self.out_of_order += 1
        return self.active.pop(match)

class Aic2AdmissionModel:
    """Model global AIC2 masking versus per-CPU Windows IRQL."""

    def __init__(self, priorities, allowed, line_priority):
        self.priorities = list(priorities)
        self.allowed = allowed
        self.line_priority = line_priority
        self.enabled = True
        self.active = False
        self.priority_masked = False
        self.masked = False
        self.writes = 0

    def service_mask(self):
        return sum(
            1 << cpu
            for cpu, priority in enumerate(self.priorities)
            if self.allowed & (1 << cpu)
            and self.line_priority > priority
        )

    def program(self, force, hardware_masked=False):
        blocked = self.enabled and self.service_mask() == 0
        changed = blocked != self.priority_masked
        self.priority_masked = blocked
        should_signal = self.enabled and not self.active and not blocked
        if self.active and not force:
            return
        if hardware_masked and not should_signal:
            return
        if force or changed:
            self.masked = not should_signal
            self.writes += 1

    def set_priority(self, cpu, priority):
        old = self.priorities[cpu]
        self.priorities[cpu] = priority
        crossed = ((self.line_priority > old) !=
                   (self.line_priority > priority))
        if crossed and self.allowed & (1 << cpu):
            self.program(force=False)

    def accept(self, cpu):
        self.masked = True  # EVENT acknowledgement auto-masks the source.
        self.active = True
        service = self.service_mask()
        if service & (1 << cpu):
            return ("local", cpu)
        remote = service & ~(1 << cpu)
        if remote:
            target = (remote & -remote).bit_length() - 1
            return ("forward", target)
        self.active = False
        self.program(force=True, hardware_masked=True)
        return ("defer", None)

    def eoi(self):
        self.active = False
        self.program(force=True, hardware_masked=True)

def has_active_ipi_token(stack, raw):
    return any(kind == "ipi" and token == raw for kind, token in stack)

def function_body(source: str, name: str, next_name: str) -> str:
    try:
        start = source.index(f"\n{name}(")
        end = source.index(f"\n{next_name}(", start)
    except ValueError:
        raise AssertionError(f"cannot isolate {name}")
    return source[start:end]

class FastIpiModelTests(unittest.TestCase):
    def test_failed_prepare_cannot_publish_or_erase_concurrent_work(self):
            model = FastIpiPublicationModel()
            self.assertTrue(model.publish(3))
            self.assertFalse(model.publish(3, prepare_ok=False))
            self.assertEqual(model.pending, 1 << 3)
            self.assertEqual(model.rings, 1)

    def test_duplicate_pending_class_keeps_a_new_wake_edge(self):
            model = FastIpiPublicationModel()
            model.publish(2)
            model.publish(2)
            self.assertEqual(model.pending, 1 << 2)
            self.assertEqual(model.rings, 2)

    def test_same_class_published_during_active_transaction_survives_eoi(self):
            model = FastIpiPublicationModel()
            model.publish(1)
            self.assertEqual(model.accept(), 1)
            model.publish(1)
            self.assertEqual(model.pending, 1 << 1)
            rings_before_eoi = model.rings
            model.eoi()
            self.assertEqual(model.pending, 1 << 1)
            self.assertEqual(model.rings, rings_before_eoi + 1)

    def test_aic2_global_admission_forwards_to_a_serviceable_cpu(self):
            model = Aic2AdmissionModel(
                priorities=[13, 0], allowed=0b11, line_priority=11
            )
            self.assertEqual(model.accept(0), ("forward", 1))
            self.assertTrue(model.active)
            self.assertTrue(model.masked)

    def test_priority_drop_releases_a_deferred_source(self):
            model = Aic2AdmissionModel(
                priorities=[13, 13], allowed=0b11, line_priority=11
            )
            self.assertEqual(model.accept(0), ("defer", None))
            self.assertTrue(model.priority_masked)
            self.assertTrue(model.masked)
            self.assertEqual(model.writes, 0)
            model.set_priority(1, 0)
            self.assertFalse(model.priority_masked)
            self.assertFalse(model.masked)
            self.assertEqual(model.writes, 1)

    def test_irql_transition_cannot_unmask_an_active_source(self):
            model = Aic2AdmissionModel(
                priorities=[13, 0], allowed=0b11, line_priority=11
            )
            self.assertEqual(model.accept(0), ("forward", 1))
            writes_at_accept = model.writes
            model.set_priority(1, 13)
            model.set_priority(1, 0)
            self.assertTrue(model.masked)
            self.assertEqual(model.writes, writes_at_accept)
            model.eoi()
            self.assertFalse(model.masked)

    def test_outer_ipi_eoi_preserves_a_nested_hardware_owner(self):
            model = ActiveTokenSetModel()
            ipi = 0x61040001
            hardware = 0x00010728
            model.accept("ipi", ipi)
            model.accept("hardware", hardware)
    
            self.assertEqual(model.eoi(ipi), ("ipi", ipi))
            self.assertEqual(model.active, [("hardware", hardware)])
            self.assertEqual(model.out_of_order, 1)
            self.assertEqual(model.mismatches, 0)
    
            self.assertEqual(model.eoi(hardware), ("hardware", hardware))
            self.assertEqual(model.active, [])

    def test_unknown_eoi_token_preserves_every_active_owner(self):
            model = ActiveTokenSetModel()
            model.accept("ipi", 0x61040001)
            model.accept("hardware", 0x00010728)
            before = list(model.active)
    
            self.assertIsNone(model.eoi(0xDEADBEEF))
            self.assertEqual(model.active, before)
            self.assertEqual(model.mismatches, 1)


HCR_IMO = 1 << 4

HCR_VI = 1 << 7

HCR_FMO = 1 << 3

class NativeAicHcrModel:
    """Reference policy for the retained synthetic bridge doorbell helper."""

    def __init__(self):
        self.hcr = 0
        self.phase = "mu"
        self.deferred = False
        self.pending = False
        self.carrier_active = False

    def enter_cpu(self):
        self.hcr |= HCR_FMO
        self.hcr &= ~(HCR_IMO | HCR_VI)
        if self.phase == "carrier":
            # Startup carrier is the one intentional exception to the
            # Windows-ready native policy.
            self.hcr |= HCR_IMO

    def sync(self):
        # hv_native_aic_doorbell_sync() is intentionally a Windows-ready
        # helper. The startup carrier has its own direct HCR.VI policy in
        # hv_update_fiq().
        if self.phase != "ready":
            return
        self.hcr |= HCR_FMO
        if self.deferred:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.carrier_active:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.pending:
            self.hcr |= HCR_IMO | HCR_VI
        else:
            self.hcr &= ~(HCR_IMO | HCR_VI)

class NativeAicTimerModel:
    """Reference state for one CPU-local physical timer source.

    Windows-ready delivery has two distinct edges: the first asserted timer
    condition creates one synthetic EVENT, and a guest timer write completes
    that reflected generation.  Reading EVENT only consumes the wakeup; it
    must not re-enable the physical source while the old deadline is still
    asserted.
    """

    def __init__(self, event_code):
        self.event_code = event_code
        self.fiq_count = 0
        self.reflection_pending = False
        self.event_unread = False
        self.fiq_enabled = True

    def observe(self, asserted):
        """Observe timer status and return whether a new EVENT was posted."""

        if asserted:
            self.fiq_enabled = False
            if self.reflection_pending:
                return False
            self.fiq_count += 1
            self.reflection_pending = True
            self.event_unread = True
            return True

        if self.reflection_pending:
            # A still-pending generation keeps the physical FIQ suppressed.
            self.fiq_enabled = False
            return False

        self.fiq_enabled = True
        self.event_unread = False
        return False

    def read_event(self):
        """Consume the synthetic wakeup without completing the timer edge."""

        if not self.event_unread:
            return None
        self.event_unread = False
        return self.event_code

    def guest_timer_write(self):
        """Model the trapped timer write/SMC completion edge."""

        self.reflection_pending = False
        self.event_unread = False
        self.fiq_enabled = True

class NativeAicFastIpiModel:
    """Reference ordering for the proven Fast-IPI latch and guest tag."""

    def __init__(self):
        self.latch_pending = False
        self.guest_tag = False
        self.deliverable = False

    def fiq(self, publish_tag_after_first_exchange=False):
        # The first exchange handles the normal guest-write-before-FIQ case.
        guest_taken = self.guest_tag
        self.guest_tag = False

        # The physical edge must be cleared before the short FIQ return path.
        self.latch_pending = False

        # A sender racing the physical acknowledge is consumed by the second
        # exchange; a later sender raises a fresh FIQ.
        if publish_tag_after_first_exchange:
            self.guest_tag = True
        guest_taken = self.guest_tag or guest_taken
        self.guest_tag = False
        self.deliverable |= guest_taken
        return guest_taken

class NativeAicIpiTransactionModel:
    """Reference model for m1n1's generation-tagged native transport."""

    DELIVERABLE = 1 << 0
    INFLIGHT = 1 << 1
    RETRY_ARMED = 1 << 2
    GENERATION_MASK = 0x7

    def __init__(self):
        self.state = 0
        self.generation = 0

    def publish(self):
        self.state |= self.DELIVERABLE

    def begin(self):
        if self.state & self.INFLIGHT and self.state & self.RETRY_ARMED:
            self.state &= ~self.RETRY_ARMED
            return self.generation
        if not (self.state & self.DELIVERABLE) or self.state & self.INFLIGHT:
            return None

        self.generation = (self.generation + 1) & self.GENERATION_MASK
        self.state &= ~(self.DELIVERABLE | self.RETRY_ARMED)
        self.state |= self.INFLIGHT
        return self.generation

    def arm_retry(self):
        if self.state & self.INFLIGHT:
            self.state |= self.RETRY_ARMED

    def commit(self):
        if not (self.state & self.INFLIGHT):
            return False
        self.state &= ~(self.INFLIGHT | self.RETRY_ARMED)
        return True

def classify_event(raw_event, reserved_start, reserved_end, pending_kind=None):
    """Classify one AIC EVENT read without inventing a new hardware type."""

    raw_irq = raw_event & 0xFFFF
    raw_type = (raw_event >> 16) & 0xFF
    is_reserved = (
        raw_type == 1 and reserved_start <= raw_irq < reserved_end
    )
    if raw_event and not is_reserved:
        return "real", raw_event
    if is_reserved:
        return "stale-reserved", 0
    if pending_kind is not None:
        return pending_kind, 1
    return "spurious", 0

class NativeAicModelTests(unittest.TestCase):
    def test_doorbell_sync_deferred_real_irq_dominates_synthetic_pending(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            model.hcr = HCR_IMO | HCR_VI
            model.deferred = True
            model.pending = True
            model.sync()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)
    
            # Repeated FIQ/timer maintenance cannot bypass the guard. Once the
            # real EVENT read auto-masks the physical source, the same owner
            # immediately restores transport for the still-pending work.
            for _ in range(32):
                model.sync()
                self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)
            model.deferred = False
            model.sync()
            self.assertEqual(
                model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI
            )

    def test_timer_rearm_preserves_an_unrelated_ipi_doorbell(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            timer_pending = True
            ipi_pending = True
            model.pending = timer_pending or ipi_pending
            model.sync()
            timer_pending = False
            model.pending = timer_pending or ipi_pending
            model.sync()
            self.assertEqual(
                model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI
            )

    def test_doorbell_sync_deferred_guard_beats_carrier_state(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            model.hcr = HCR_IMO | HCR_VI
            model.deferred = True
            model.carrier_active = True
            model.pending = True
            model.sync()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_active_carrier_never_requests_virtual_irq(self):
            model = NativeAicHcrModel()
            model.phase = "carrier"
            model.enter_cpu()
            model.carrier_active = True
            model.pending = True
            model.sync()
            self.assertEqual(model.hcr & HCR_VI, 0)
            self.assertEqual(model.hcr & HCR_IMO, HCR_IMO)

    def test_hcr_sync_is_idempotent_without_state_changes(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            model.pending = True
            model.sync()
            first = model.hcr
            model.sync()
            self.assertEqual(model.hcr, first)

    def test_startup_carrier_is_the_only_enter_cpu_imo_exception(self):
            model = NativeAicHcrModel()
            model.phase = "carrier"
            model.enter_cpu()
            self.assertEqual(model.hcr & HCR_IMO, HCR_IMO)
            model.phase = "ready"
            model.enter_cpu()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_ready_pending_arms_both_bits_and_idle_clears_them(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            model.pending = True
            model.sync()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), HCR_IMO | HCR_VI)
            model.pending = False
            model.sync()
            self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

    def test_active_carrier_suppresses_a_ready_doorbell(self):
            model = NativeAicHcrModel()
            model.phase = "ready"
            model.hcr = HCR_IMO | HCR_VI
            model.carrier_active = True
            model.pending = True
            model.sync()
            self.assertEqual(model.hcr & HCR_VI, 0)
            self.assertEqual(model.hcr & HCR_IMO, 0)

    def test_fast_ipi_short_fiq_path_clears_physical_latch(self):
            model = NativeAicFastIpiModel()
            model.latch_pending = True
            self.assertFalse(model.fiq())
            self.assertFalse(model.latch_pending)
    
            model.latch_pending = True
            self.assertTrue(model.fiq(publish_tag_after_first_exchange=True))
            self.assertFalse(model.latch_pending)
            self.assertTrue(model.deliverable)

    def test_fast_ipi_retry_reuses_generation_but_new_publication_survives_eoi(self):
            model = NativeAicIpiTransactionModel()
            model.publish()
            first = model.begin()
            self.assertEqual(first, 1)
    
            model.arm_retry()
            self.assertEqual(model.begin(), first)
    
            model.publish()
            self.assertTrue(model.commit())
            self.assertTrue(model.state & model.DELIVERABLE)
            self.assertEqual(model.begin(), 2)

    def test_timer_reflection_coalesces_until_guest_rearm(self):
            timer = NativeAicTimerModel(event_code=2)
    
            self.assertTrue(timer.observe(asserted=True))
            self.assertEqual(timer.fiq_count, 1)
            self.assertTrue(timer.event_unread)
            self.assertFalse(timer.fiq_enabled)
    
            # Repeated status observations do not create a second level event.
            self.assertFalse(timer.observe(asserted=True))
            self.assertEqual(timer.fiq_count, 1)
    
            # EVENT consumption clears only the HCR wake condition.  The physical
            # timer remains masked until Windows programs its next deadline.
            self.assertEqual(timer.read_event(), 2)
            self.assertFalse(timer.event_unread)
            self.assertTrue(timer.reflection_pending)
            self.assertFalse(timer.observe(asserted=False))
            self.assertFalse(timer.fiq_enabled)
    
            timer.guest_timer_write()
            self.assertFalse(timer.reflection_pending)
            self.assertTrue(timer.fiq_enabled)
            self.assertTrue(timer.observe(asserted=True))
            self.assertEqual(timer.fiq_count, 2)

    def test_physical_and_virtual_timer_generations_are_independent(self):
            physical = NativeAicTimerModel(event_code=2)
            virtual = NativeAicTimerModel(event_code=3)
    
            self.assertTrue(physical.observe(asserted=True))
            self.assertTrue(virtual.observe(asserted=True))
            self.assertEqual(physical.read_event(), 2)
            self.assertEqual(virtual.read_event(), 3)
            self.assertTrue(physical.reflection_pending)
            self.assertTrue(virtual.reflection_pending)
    
            physical.guest_timer_write()
            self.assertFalse(physical.reflection_pending)
            self.assertTrue(virtual.reflection_pending)

    def test_real_event_is_passed_through_and_reserved_event_is_consumed(self):
            reserved_start = 1000
            reserved_end = 1008
            real = (1 << 16) | 37
            stale = (1 << 16) | 1002
            self.assertEqual(
                classify_event(real, reserved_start, reserved_end),
                ("real", real),
            )
            self.assertEqual(
                classify_event(stale, reserved_start, reserved_end),
                ("stale-reserved", 0),
            )


if __name__ == "__main__":
    unittest.main()
