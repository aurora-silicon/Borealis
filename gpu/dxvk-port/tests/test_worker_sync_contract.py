#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Keep the 0.1.665 DXVK worker A/B scoped to the live-proven contract."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PATCHES = ROOT / "patches"
FALLBACK = (PATCHES / "0004-windows-lost-wake-fallback.patch").read_text()

assert "SleepConditionVariableSRW" in FALLBACK
assert "lock.unlock();" in FALLBACK
assert "Sleep(1);" in FALLBACK
assert "lock.lock();" in FALLBACK
assert "while (!TryAcquireSRWLockExclusive" in FALLBACK

# The post-0.1.653 experiment changed all condition variables and fence waits
# together. It must not silently re-enter the package under its old name.
assert not (PATCHES / "0011-timer-independent-windows-workers.patch").exists()
for patch in PATCHES.glob("*.patch"):
    text = patch.read_text()
    assert "Semaphore-backed condition variable implementation" not in text
    assert "m_teardownSemaphore" not in text

print("dxvk-worker-sync contract: PASS (0.1.653 predicate polling restored)")
