#!/usr/bin/env python3
"""Enable the target-side m1n1 watchdog for stalled DXE bring-up."""

import os


hv.wdt_cpu = int(os.environ.get("AURORA_HV_WDT_CPU", "1"), 0)
print(f"Armed EL2 DXE watchdog on CPU {hv.wdt_cpu}")
