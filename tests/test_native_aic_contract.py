#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Hardware-free invariants for the native-AIC routing boundary.

The model is intentionally small: it covers only the HCR doorbell policy and
the raw EVENT classification.  The production implementation remains in
m1n1; these tests make the safety invariants executable before a new image is
put on the internal-storage boot profile.
"""

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
M1N1 = ROOT.parent / "m1n1"
HCR_IMO = 1 << 4
HCR_VI = 1 << 7


class NativeAicHcrModel:
    """Reference policy for the synthetic bridge's last-resort compatibility path."""

    def __init__(self):
        self.hcr = 0
        self.phase = "mu"
        self.deferred = False
        self.pending = False
        self.carrier_active = False

    def enter_cpu(self):
        self.hcr &= ~(HCR_IMO | HCR_VI)
        if self.phase == "carrier":
            # Startup carrier is the one intentional exception to the
            # Windows-ready native policy.
            self.hcr |= HCR_IMO

    def sync(self):
        if self.phase != "ready":
            return
        if self.deferred:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.carrier_active:
            self.hcr &= ~(HCR_IMO | HCR_VI)
        elif self.pending:
            self.hcr |= HCR_IMO | HCR_VI
        else:
            self.hcr &= ~(HCR_IMO | HCR_VI)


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


class NativeAicContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.hv = (M1N1 / "src" / "hv_exc.c").read_text(encoding="utf-8")
        cls.aic = (M1N1 / "src" / "hv_aic.c").read_text(encoding="utf-8")
        cls.hv_core = (M1N1 / "src" / "hv.c").read_text(encoding="utf-8")
        cls.wdt = (M1N1 / "src" / "hv_wdt.c").read_text(encoding="utf-8")

    def test_deferred_real_irq_dominates_every_synthetic_pending_source(self):
        model = NativeAicHcrModel()
        model.phase = "ready"
        model.hcr = HCR_IMO | HCR_VI
        model.deferred = True
        model.pending = True
        model.sync()
        self.assertEqual(model.hcr & (HCR_IMO | HCR_VI), 0)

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

    def test_binary_trace_has_context_without_hot_path_uart(self):
        self.assertIn("HV_NATIVE_AIC_TRACE_DEPTH 64", self.aic)
        self.assertIn("struct hv_native_aic_trace_entry", self.aic)
        self.assertIn("ctx->regs[18]", self.aic)
        self.assertIn("ctx->spsr", self.aic)
        self.assertIn("ctx->far", self.aic)
        start = self.aic.index("void hv_native_aic_trace_record(")
        end = self.aic.index("void hv_native_aic_trace_context(", start)
        body = self.aic[start:end]
        self.assertNotIn("printf", body)
        self.assertIn("__atomic_fetch_add", self.aic)
        self.assertIn("hv_native_aic_trace_dump();", self.wdt)

    def test_hcr_writes_and_unhandled_brk_are_recorded(self):
        self.assertIn("HV_NATIVE_AIC_TRACE_HCR", self.hv_core)
        brk = self.hv.index("HV_NATIVE_AIC_TRACE_BRK")
        proxy = self.hv.index("hv_exc_proxy(ctx, START_EXCEPTION_LOWER, EXC_SYNC", brk)
        self.assertLess(brk, proxy)
        self.assertIn("HV_NATIVE_AIC_TRACE_EVENT_REAL", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_EVENT_RESERVED", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_IPI_BEGIN", self.hv)
        self.assertIn("HV_NATIVE_AIC_TRACE_IPI_COMMIT", self.hv)

    def test_trace_context_keeps_the_x18_and_exception_registers_together(self):
        context_start = self.aic.index("void hv_native_aic_trace_context(")
        context_end = self.aic.index("void hv_native_aic_trace_dump(", context_start)
        context = self.aic[context_start:context_end]
        for field in ("ctx->esr", "ctx->far", "ctx->elr", "ctx->regs[18]", "ctx->spsr"):
            self.assertIn(field, context)


if __name__ == "__main__":
    unittest.main()
