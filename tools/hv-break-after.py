#!/usr/bin/env python3
"""Arm a deterministic m1n1 hypervisor break before starting a guest."""

import os
import threading
import time


delay = float(os.environ.get("AURORA_HV_BREAK_AFTER", "15"))


def break_guest():
    time.sleep(delay)
    hv._sigint_pending = True
    hv.interrupt()


threading.Thread(target=break_guest, name="aurora-hv-break", daemon=True).start()
print(f"Armed hypervisor break in {delay:g} seconds")
